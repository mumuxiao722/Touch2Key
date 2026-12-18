/* Sway runtime touch-seat setup for native layer-shell sessions.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#define _GNU_SOURCE
#include "sway.h"
#include "json.h"
#include "util.h"
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define T2K_SWAY_TOUCH_SEAT "touch2key-touch"
#define T2K_SWAY_IPC_GET_SEATS 101u
#define T2K_SWAY_IPC_RUN_COMMAND 0u

static int sway_connect(const char *path)
{
    if (!path || !*path) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return fd;
}

static bool write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool read_all(int fd, void *buf, size_t len)
{
    char *p = buf;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static char *sway_ipc_request(int fd, uint32_t type, const char *payload,
                              size_t payload_len)
{
    uint8_t hdr[14];
    memcpy(hdr, "i3-ipc", 6);
    memcpy(hdr + 6, &payload_len, 4);
    memcpy(hdr + 10, &type, 4);
    if (!write_all(fd, hdr, sizeof(hdr))) return NULL;
    if (payload_len && !write_all(fd, payload, payload_len)) return NULL;
    uint8_t rh[14];
    if (!read_all(fd, rh, sizeof(rh))) return NULL;
    if (memcmp(rh, "i3-ipc", 6) != 0) return NULL;
    uint32_t rlen = 0;
    memcpy(&rlen, rh + 6, 4);
    if (rlen > 8u * 1024u * 1024u) return NULL;
    char *reply = malloc((size_t)rlen + 1);
    if (!reply) return NULL;
    if (rlen && !read_all(fd, reply, rlen)) {
        free(reply);
        return NULL;
    }
    reply[rlen] = '\0';
    return reply;
}

static bool sway_run_command(int fd, const char *cmd)
{
    char *reply = sway_ipc_request(fd, T2K_SWAY_IPC_RUN_COMMAND, cmd, strlen(cmd));
    if (!reply) return false;
    char err[128] = "";
    struct json_value *v = json_parse(reply, err, sizeof(err));
    free(reply);
    if (!v) return false;
    bool any = false, all_ok = true;
    if (v->type == JSON_ARRAY) {
        for (size_t i = 0; i < v->u.array.count; i++) {
            const struct json_value *item = v->u.array.items[i];
            bool ok = false;
            if (json_get_bool(item, "success", &ok)) {
                any = true;
                if (!ok) all_ok = false;
            }
        }
    }
    json_free(v);
    return any && all_ok;
}

struct id_list {
    char **ids;
    size_t count, cap;
};

static void id_list_add_unique(struct id_list *l, const char *id)
{
    if (!id || !*id) return;
    for (size_t i = 0; i < l->count; i++)
        if (strcmp(l->ids[i], id) == 0) return;
    if (l->count == l->cap) {
        size_t nc = l->cap ? l->cap * 2 : 4;
        char **ni = realloc(l->ids, nc * sizeof(*ni));
        if (!ni) return;
        l->ids = ni;
        l->cap = nc;
    }
    l->ids[l->count] = strdup(id);
    if (l->ids[l->count]) l->count++;
}

static void id_list_free(struct id_list *l)
{
    for (size_t i = 0; i < l->count; i++) free(l->ids[i]);
    free(l->ids);
    l->ids = NULL;
    l->count = l->cap = 0;
}

static char *find_sway_socket(void)
{
    const char *env = getenv("SWAYSOCK");
    if (env && *env && access(env, F_OK) == 0) return strdup(env);
    const char *rdir = getenv("XDG_RUNTIME_DIR");
    char fallback[128];
    if (!rdir || !*rdir) {
        snprintf(fallback, sizeof(fallback), "/run/user/%d", (int)getuid());
        rdir = fallback;
    }
    DIR *d = opendir(rdir);
    if (!d) return NULL;
    char prefix[64];
    snprintf(prefix, sizeof(prefix), "sway-ipc.%d.", (int)getuid());
    char *found = NULL;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, prefix, strlen(prefix)) != 0) continue;
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", rdir, de->d_name);
        int fd = sway_connect(path);
        if (fd >= 0) {
            close(fd);
            found = strdup(path);
            break;
        }
    }
    closedir(d);
    return found;
}

void t2k_sway_init(struct t2k_sway_state *st)
{
    memset(st, 0, sizeof(*st));
    st->fd = -1;
}

void t2k_sway_prepare(struct t2k_sway_state *st, bool move_touch_devices)
{
    if (!st || st->active) return;
    char *sock = find_sway_socket();
    if (!sock) return;
    snprintf(st->sock_path, sizeof(st->sock_path), "%s", sock);
    int fd = sway_connect(sock);
    if (fd < 0) {
        free(sock);
        return;
    }
    st->is_sway = true;
    if (!move_touch_devices) {
        close(fd);
        free(sock);
        return;
    }
    st->fd = fd;
    st->active = true;

    char *reply = sway_ipc_request(fd, T2K_SWAY_IPC_GET_SEATS, NULL, 0);
    if (!reply) {
        T2K_WARN("sway: GET_SEATS failed; leaving input seats unchanged");
        free(sock);
        return;
    }
    char err[128] = "";
    struct json_value *root = json_parse(reply, err, sizeof(err));
    free(reply);
    if (!root || root->type != JSON_ARRAY) {
        T2K_WARN("sway: cannot parse GET_SEATS reply");
        if (root) json_free(root);
        free(sock);
        return;
    }
    struct id_list touches;
    memset(&touches, 0, sizeof(touches));
    for (size_t i = 0; i < root->u.array.count; i++) {
        const struct json_value *seat = root->u.array.items[i];
        const struct json_value *devs = json_object_get(seat, "devices");
        if (!devs || devs->type != JSON_ARRAY) continue;
        for (size_t k = 0; k < devs->u.array.count; k++) {
            const struct json_value *dev = devs->u.array.items[k];
            const char *type = json_get_string(dev, "type");
            const char *ident = json_get_string(dev, "identifier");
            if (type && strcmp(type, "touch") == 0 && ident)
                id_list_add_unique(&touches, ident);
        }
    }
    json_free(root);

    int moved = 0;
    for (size_t i = 0; i < touches.count; i++) {
        char cmd[512];
        snprintf(cmd, sizeof(cmd), "seat %s attach %s",
                 T2K_SWAY_TOUCH_SEAT, touches.ids[i]);
        if (sway_run_command(fd, cmd)) moved++;
        else T2K_WARN("sway: command failed: %s", cmd);
    }
    if (moved > 0) {
        st->modified = true;
        T2K_INFO("sway: moved %d touch device(s) to seat %s",
                 moved, T2K_SWAY_TOUCH_SEAT);
        for (size_t i = 0; i < touches.count; i++)
            T2K_INFO("sway: touch device %s", touches.ids[i]);
    }
    id_list_free(&touches);
    free(sock);
}

bool t2k_sway_restore_socket(const char *sock_path)
{
    if (!sock_path || !*sock_path) return false;
    int fd = sway_connect(sock_path);
    if (fd < 0) return false;
    bool ok = sway_run_command(fd, "reload");
    close(fd);
    return ok;
}

bool t2k_sway_cleanup(struct t2k_sway_state *st)
{
    if (!st || !st->active) return true;
    bool ok = true;
    if (st->modified && st->fd >= 0) {
        ok = sway_run_command(st->fd, "reload");
        if (ok)
            T2K_INFO("sway: reloaded seat config");
        else
            T2K_WARN("sway: config reload failed while restoring input seats");
    }
    if (st->fd >= 0) close(st->fd);
    st->fd = -1;
    st->active = false;
    st->modified = false;
    return ok;
}
