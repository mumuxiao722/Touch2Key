/* Sway runtime touch-seat setup for native layer-shell sessions.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#define _GNU_SOURCE
#include "sway.h"
#include "json.h"
#include "util.h"
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define T2K_SWAY_MOUSE_SEAT "touch2key-mouse"
#define T2K_SWAY_DEFAULT_SEAT "seat0"
#define T2K_SWAY_IPC_RUN_COMMAND 0u
#define T2K_SWAY_IPC_GET_OUTPUTS 3u
#define T2K_SWAY_IPC_GET_TREE 4u
#define T2K_SWAY_IPC_GET_INPUTS 100u
#define T2K_SWAY_IPC_GET_SEATS 101u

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

struct dev_owner {
    char *id;
    char *seat;
};

struct owner_list {
    struct dev_owner *items;
    size_t count, cap;
};

static void owner_list_add_unique(struct owner_list *l, const char *id,
                                  const char *seat)
{
    if (!id || !*id) return;
    for (size_t i = 0; i < l->count; i++)
        if (strcmp(l->items[i].id, id) == 0 &&
            strcmp(l->items[i].seat, seat ? seat : "") == 0)
            return;
    if (l->count == l->cap) {
        size_t nc = l->cap ? l->cap * 2 : 8;
        struct dev_owner *ni = realloc(l->items, nc * sizeof(*ni));
        if (!ni) return;
        l->items = ni;
        l->cap = nc;
    }
    l->items[l->count].id = strdup(id);
    l->items[l->count].seat = strdup(seat ? seat : "");
    if (l->items[l->count].id && l->items[l->count].seat)
        l->count++;
    else {
        free(l->items[l->count].id);
        free(l->items[l->count].seat);
    }
}

static void owner_list_free(struct owner_list *l)
{
    for (size_t i = 0; i < l->count; i++) {
        free(l->items[i].id);
        free(l->items[i].seat);
    }
    free(l->items);
    memset(l, 0, sizeof(*l));
}

static bool sway_set_seat_fallback(int fd, const char *seat, bool enabled)
{
    if (!seat || !*seat) return false;
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "seat %s fallback %s",
             seat, enabled ? "true" : "false");
    return sway_run_command(fd, cmd);
}

/* Keep the helper seat alive forever: destroying a Sway seat makes XWayland
 * leave its XInput slave devices behind as disabled entries.  Only fallback
 * flags change between runs, so the existing XWayland seat/device group is
 * reused instead of allocating a new one on every touch2key start. */
static bool sway_restore_seat_fallbacks_list(int fd,
                                             const char *const *seats, int n)
{
    bool ok = true;
    int restored = 0;
    /* Re-enable the original fallback seats before dropping the temporary
     * helper fallback so input devices never become ownerless mid-restore. */
    for (int i = 0; i < n; i++) {
        if (!seats || !seats[i] || !*seats[i]) continue;
        if (strcmp(seats[i], T2K_SWAY_MOUSE_SEAT) == 0) continue;
        if (!sway_set_seat_fallback(fd, seats[i], true)) {
            T2K_WARN("sway: failed to restore fallback seat %s", seats[i]);
            ok = false;
        } else {
            restored++;
        }
    }
    if (!sway_set_seat_fallback(fd, T2K_SWAY_MOUSE_SEAT, false)) {
        T2K_WARN("sway: failed to disable helper seat fallback");
        ok = false;
    }
    T2K_INFO("sway: restored %d original fallback seat(s)", restored);
    return ok;
}

static bool sway_restore_seat_fallbacks(int fd, const char *fallback_seat)
{
    const char *seats[1];
    seats[0] = fallback_seat && *fallback_seat ? fallback_seat :
               T2K_SWAY_DEFAULT_SEAT;
    return sway_restore_seat_fallbacks_list(fd, seats, 1);
}

#define SWAY_MAX_INPUT_DEVS 64
#define SWAY_MAX_SEAT_NAMES 16
#define SWAY_T2K_VPTR_ID "0:0:wlr_virtual_pointer_v1"

struct sway_input_dev {
    char id[192];
    bool touch;
    bool pointer;
    char seats[SWAY_MAX_SEAT_NAMES][64];
    int nseats;
};
struct sway_input_map {
    struct sway_input_dev devs[SWAY_MAX_INPUT_DEVS];
    int ndevs;
    char seats[SWAY_MAX_SEAT_NAMES][64];
    int nseats;
};

static int sway_map_seat_index(struct sway_input_map *m, const char *name)
{
    if (!name || !*name) return -1;
    for (int i = 0; i < m->nseats; i++)
        if (strcmp(m->seats[i], name) == 0) return i;
    if (m->nseats >= SWAY_MAX_SEAT_NAMES) return -1;
    snprintf(m->seats[m->nseats], sizeof(m->seats[0]), "%s", name);
    return m->nseats++;
}

static int sway_map_dev_index(struct sway_input_map *m, const char *id)
{
    if (!id || !*id) return -1;
    for (int i = 0; i < m->ndevs; i++)
        if (strcmp(m->devs[i].id, id) == 0) return i;
    if (m->ndevs >= SWAY_MAX_INPUT_DEVS) return -1;
    struct sway_input_dev *d = &m->devs[m->ndevs];
    memset(d, 0, sizeof(*d));
    snprintf(d->id, sizeof(d->id), "%s", id);
    return m->ndevs++;
}

static bool sway_map_add_dev_seat(struct sway_input_dev *d, const char *seat)
{
    if (!seat || !*seat) return true;
    for (int i = 0; i < d->nseats; i++)
        if (strcmp(d->seats[i], seat) == 0) return true;
    if (d->nseats >= SWAY_MAX_SEAT_NAMES) return false;
    snprintf(d->seats[d->nseats], sizeof(d->seats[0]), "%s", seat);
    d->nseats++;
    return true;
}

static bool sway_collect_input_map(int fd, struct sway_input_map *m)
{
    memset(m, 0, sizeof(*m));
    char *reply = sway_ipc_request(fd, T2K_SWAY_IPC_GET_SEATS, NULL, 0);
    if (!reply) return false;
    char err[128] = "";
    struct json_value *root = json_parse(reply, err, sizeof(err));
    free(reply);
    if (!root || root->type != JSON_ARRAY) {
        if (root) json_free(root);
        return false;
    }
    for (size_t i = 0; i < root->u.array.count; i++) {
        const struct json_value *seat = root->u.array.items[i];
        const char *seat_name = json_get_string(seat, "name");
        if (!seat_name || !*seat_name) continue;
        sway_map_seat_index(m, seat_name);
        const struct json_value *devs = json_object_get(seat, "devices");
        if (!devs || devs->type != JSON_ARRAY) continue;
        for (size_t k = 0; k < devs->u.array.count; k++) {
            const struct json_value *dev = devs->u.array.items[k];
            const char *type = json_get_string(dev, "type");
            const char *ident = json_get_string(dev, "identifier");
            if (!type || !ident) continue;
            if (strcmp(type, "touch") != 0 && strcmp(type, "pointer") != 0)
                continue;
            int di = sway_map_dev_index(m, ident);
            if (di < 0) continue;
            if (strcmp(type, "touch") == 0) m->devs[di].touch = true;
            else m->devs[di].pointer = true;
            sway_map_add_dev_seat(&m->devs[di], seat_name);
        }
    }
    json_free(root);
    return true;
}

static bool sway_map_dev_on_seat(const struct sway_input_map *m,
                                 const char *id, const char *seat)
{
    for (int i = 0; i < m->ndevs; i++) {
        if (strcmp(m->devs[i].id, id) != 0) continue;
        for (int j = 0; j < m->devs[i].nseats; j++)
            if (strcmp(m->devs[i].seats[j], seat) == 0) return true;
        return false;
    }
    return false;
}

static bool sway_is_t2k_virtual_pointer(const char *id)
{
    return id && strcmp(id, SWAY_T2K_VPTR_ID) == 0;
}

static void sway_collect_other_devices(int fd, struct owner_list *others);

/* Discover every original fallback seat before touching any fallback flag.
 * Sway IPC does not expose fallback flags directly, so we enable the
 * persistent empty helper seat as a probe: unassigned touch/pointer devices
 * appear in the helper AND in every original fallback seat.  Explicitly
 * attached input devices do not move to the helper; if any exist (or the
 * observed seat sets are inconsistent) isolation is aborted safely because
 * fallback toggling cannot move explicit attachments without losing their
 * original ownership.  On success the helper is the sole fallback seat; the
 * original fallback list is saved in st for normal/guard restoration. */
static bool sway_enter_isolated_seat(struct t2k_sway_state *st)
{
    int fd = st->fd;
    struct sway_input_map orig;
    if (!sway_collect_input_map(fd, &orig)) {
        T2K_WARN("sway: cannot read input ownership; skipping seat isolation");
        return false;
    }
    bool have_target = false;
    for (int i = 0; i < orig.ndevs; i++) {
        if (sway_is_t2k_virtual_pointer(orig.devs[i].id)) continue;
        if (orig.devs[i].touch || orig.devs[i].pointer) have_target = true;
    }
    if (!have_target) {
        T2K_WARN("sway: no touch/pointer devices to isolate");
        return false;
    }

    if (!sway_set_seat_fallback(fd, T2K_SWAY_MOUSE_SEAT, true)) {
        T2K_WARN("sway: failed to enable helper seat fallback for discovery");
        return false;
    }
    struct sway_input_map after;
    if (!sway_collect_input_map(fd, &after)) {
        sway_set_seat_fallback(fd, T2K_SWAY_MOUSE_SEAT, false);
        T2K_WARN("sway: cannot verify helper fallback ownership; skipping isolation");
        return false;
    }

    int unassigned = 0;
    int explicit_devs = 0;
    char explicit_id[192] = "";
    char explicit_seat[64] = "";
    /* Borrow seat names from the immutable 'after' map until we copy them
     * into st. Rollback and normal cleanup both take an array of pointers. */
    const char *fallback_list[T2K_MAX_FALLBACK_SEATS];
    int nfallback = 0;
    bool ambiguous = false;
    for (int i = 0; i < orig.ndevs; i++) {
        const char *id = orig.devs[i].id;
        if (sway_is_t2k_virtual_pointer(id)) continue;
        if (!orig.devs[i].touch && !orig.devs[i].pointer) continue;
        const struct sway_input_dev *ad = NULL;
        for (int k = 0; k < after.ndevs; k++)
            if (strcmp(after.devs[k].id, id) == 0) { ad = &after.devs[k]; break; }
        if (!ad || !sway_map_dev_on_seat(&after, id, T2K_SWAY_MOUSE_SEAT)) {
            explicit_devs++;
            if (!explicit_id[0]) {
                snprintf(explicit_id, sizeof(explicit_id), "%s", id);
                if (orig.devs[i].nseats > 0)
                    snprintf(explicit_seat, sizeof(explicit_seat), "%s",
                             orig.devs[i].seats[0]);
            }
            continue;
        }
        unassigned++;
        for (int j = 0; j < ad->nseats; j++) {
            const char *seat = ad->seats[j];
            if (strcmp(seat, T2K_SWAY_MOUSE_SEAT) == 0) continue;
            bool found = false;
            for (int f = 0; f < nfallback; f++)
                if (strcmp(fallback_list[f], seat) == 0) { found = true; break; }
            if (!found) {
                if (nfallback >= T2K_MAX_FALLBACK_SEATS) {
                    ambiguous = true;
                    break;
                }
                fallback_list[nfallback++] = seat;
            }
        }
    }
    if (unassigned == 0 || explicit_devs > 0 || ambiguous) {
        sway_set_seat_fallback(fd, T2K_SWAY_MOUSE_SEAT, false);
        if (explicit_devs > 0) {
            T2K_WARN("sway: input device %s explicitly attached to seat %s cannot be isolation-moved safely; skipping Sway seat isolation",
                     explicit_id[0] ? explicit_id : "(unknown)",
                     explicit_seat[0] ? explicit_seat : "(unknown)");
        } else if (unassigned == 0) {
            T2K_WARN("sway: no fallback-attached touch/pointer device; skipping isolation to preserve explicit ownership");
        } else {
            T2K_WARN("sway: too many fallback seats or inconsistent ownership; skipping Sway seat isolation");
        }
        return false;
    }

    /* Physical non-input devices must remain on all their original seats.
     * Explicit attachment overrides the temporary helper fallback. */
    struct owner_list others;
    memset(&others, 0, sizeof(others));
    sway_collect_other_devices(fd, &others);
    int pinned = 0;
    for (size_t i = 0; i < others.count; i++) {
        const char *seat = others.items[i].seat;
        if (!seat || !*seat || strcmp(seat, T2K_SWAY_MOUSE_SEAT) == 0)
            continue;
        char cmd[512];
        snprintf(cmd, sizeof(cmd), "seat %s attach %s", seat, others.items[i].id);
        if (sway_run_command(fd, cmd)) pinned++;
        else T2K_WARN("sway: failed to pin non-input device %s on seat %s",
                      others.items[i].id, seat);
    }
    if (pinned > 0)
        T2K_INFO("sway: pinned %d non-input device seat attachment(s)", pinned);
    owner_list_free(&others);

    /* Keep the overlay's virtual pointer on the original logical seat when
     * later per-seat commands trigger input_manager_apply_seat_config(). */
    const char *primary = nfallback > 0 ? fallback_list[0] : T2K_SWAY_DEFAULT_SEAT;
    char vcmd[256];
    snprintf(vcmd, sizeof(vcmd), "seat %s attach %s", primary,
             SWAY_T2K_VPTR_ID);
    if (!sway_run_command(fd, vcmd))
        T2K_WARN("sway: failed to reserve virtual pointer on seat %s", primary);

    bool disable_ok = true;
    for (int i = 0; i < nfallback; i++) {
        if (!sway_set_seat_fallback(fd, fallback_list[i], false)) {
            disable_ok = false;
            break;
        }
    }
    if (!disable_ok) {
        sway_restore_seat_fallbacks_list(fd, fallback_list, nfallback);
        T2K_WARN("sway: failed to disable original fallback seat(s); seat isolation skipped");
        return false;
    }

    /* Verify every fallback-attached input device now belongs only to the
     * helper seat; otherwise restore the original fallback configuration. */
    struct sway_input_map final_map;
    bool verified = sway_collect_input_map(fd, &final_map);
    if (verified) {
        for (int i = 0; i < orig.ndevs && verified; i++) {
            const char *id = orig.devs[i].id;
            if (sway_is_t2k_virtual_pointer(id)) continue;
            if (!orig.devs[i].touch && !orig.devs[i].pointer) continue;
            if (!sway_map_dev_on_seat(&final_map, id, T2K_SWAY_MOUSE_SEAT)) {
                verified = false;
                break;
            }
            for (int j = 0; j < orig.nseats; j++) {
                const char *seat = orig.seats[j];
                if (strcmp(seat, T2K_SWAY_MOUSE_SEAT) == 0) continue;
                if (sway_map_dev_on_seat(&final_map, id, seat)) {
                    verified = false;
                    break;
                }
            }
        }
    }
    if (!verified) {
        sway_restore_seat_fallbacks_list(fd, fallback_list, nfallback);
        T2K_WARN("sway: input ownership verification failed after fallback change; restored original seats and skipped isolation");
        return false;
    }

    snprintf(st->fallback_seat, sizeof(st->fallback_seat), "%s", primary);
    st->n_fallback_seats = nfallback;
    for (int i = 0; i < nfallback; i++)
        snprintf(st->fallback_seats[i], sizeof(st->fallback_seats[0]), "%s",
                 fallback_list[i]);
    st->modified = true;
    T2K_INFO("sway: isolated fallback-attached touch/pointer devices on persistent seat %s (original fallback seat(s):)",
             T2K_SWAY_MOUSE_SEAT);
    for (int i = 0; i < nfallback; i++)
        T2K_INFO("sway: original fallback seat %s", fallback_list[i]);
    return true;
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

bool t2k_sway_available(void)
{
    char *sock = find_sway_socket();
    if (!sock) return false;
    free(sock);
    return true;
}

static void sway_collect_input_ids(int fd, struct id_list *touches,
                                   struct id_list *pointers)
{
    char *reply = sway_ipc_request(fd, T2K_SWAY_IPC_GET_SEATS, NULL, 0);
    if (!reply) return;
    char err[128] = "";
    struct json_value *root = json_parse(reply, err, sizeof(err));
    free(reply);
    if (!root || root->type != JSON_ARRAY) {
        if (root) json_free(root);
        return;
    }
    for (size_t i = 0; i < root->u.array.count; i++) {
        const struct json_value *seat = root->u.array.items[i];
        const struct json_value *devs = json_object_get(seat, "devices");
        if (!devs || devs->type != JSON_ARRAY) continue;
        for (size_t k = 0; k < devs->u.array.count; k++) {
            const struct json_value *dev = devs->u.array.items[k];
            const char *type = json_get_string(dev, "type");
            const char *ident = json_get_string(dev, "identifier");
            if (!type || !ident) continue;
            if (strcmp(type, "touch") == 0 && touches)
                id_list_add_unique(touches, ident);
            else if (strcmp(type, "pointer") == 0 && pointers)
                id_list_add_unique(pointers, ident);
        }
    }
    json_free(root);
}

static void sway_collect_other_devices(int fd, struct owner_list *others)
{
    char *reply = sway_ipc_request(fd, T2K_SWAY_IPC_GET_SEATS, NULL, 0);
    if (!reply) return;
    char err[128] = "";
    struct json_value *root = json_parse(reply, err, sizeof(err));
    free(reply);
    if (!root || root->type != JSON_ARRAY) {
        if (root) json_free(root);
        return;
    }
    for (size_t i = 0; i < root->u.array.count; i++) {
        const struct json_value *seat = root->u.array.items[i];
        const char *seat_name = json_get_string(seat, "name");
        const struct json_value *devs = json_object_get(seat, "devices");
        if (!devs || devs->type != JSON_ARRAY) continue;
        for (size_t k = 0; k < devs->u.array.count; k++) {
            const struct json_value *dev = devs->u.array.items[k];
            const char *type = json_get_string(dev, "type");
            const char *ident = json_get_string(dev, "identifier");
            if (!type || !ident) continue;
            if (strcmp(type, "touch") == 0 || strcmp(type, "pointer") == 0)
                continue;
            owner_list_add_unique(others, ident, seat_name);
        }
    }
    json_free(root);
}

static char *sway_find_input_seat(int fd)
{
    char *reply = sway_ipc_request(fd, T2K_SWAY_IPC_GET_SEATS, NULL, 0);
    if (!reply) return strdup(T2K_SWAY_DEFAULT_SEAT);
    char err[128] = "";
    struct json_value *root = json_parse(reply, err, sizeof(err));
    free(reply);
    if (!root || root->type != JSON_ARRAY) {
        if (root) json_free(root);
        return strdup(T2K_SWAY_DEFAULT_SEAT);
    }
    for (size_t i = 0; i < root->u.array.count; i++) {
        const struct json_value *seat = root->u.array.items[i];
        const char *seat_name = json_get_string(seat, "name");
        if (!seat_name || strcmp(seat_name, T2K_SWAY_MOUSE_SEAT) == 0)
            continue;
        const struct json_value *devs = json_object_get(seat, "devices");
        if (!devs || devs->type != JSON_ARRAY) continue;
        for (size_t k = 0; k < devs->u.array.count; k++) {
            const struct json_value *dev = devs->u.array.items[k];
            const char *type = json_get_string(dev, "type");
            if (type && (strcmp(type, "touch") == 0 ||
                         strcmp(type, "pointer") == 0)) {
                char *found = strdup(seat_name);
                json_free(root);
                return found;
            }
        }
    }
    json_free(root);
    return strdup(T2K_SWAY_DEFAULT_SEAT);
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

    struct id_list touches;
    struct id_list pointers;
    memset(&touches, 0, sizeof(touches));
    memset(&pointers, 0, sizeof(pointers));
    sway_collect_input_ids(fd, &touches, &pointers);
    bool nested_wayland = false;
    for (size_t i = 0; i < touches.count; i++)
        if (strstr(touches.ids[i], "wayland-")) nested_wayland = true;
    /* The host pointer device from the outer compositor can appear slightly
     * after the touch device/window mapping. Wait briefly so it is moved off
     * seat0 before the inner touch2key process starts; otherwise virtual and
     * physical pointers share a seat and corrupt each other's position. */
    if (nested_wayland && pointers.count == 0) {
        for (int attempt = 0; attempt < 20 && pointers.count == 0; attempt++) {
            usleep(10000);
            sway_collect_input_ids(fd, NULL, &pointers);
        }
    }

    if (touches.count == 0 && pointers.count == 0) {
        id_list_free(&touches);
        id_list_free(&pointers);
        free(sock);
        return;
    }

    /* Discovery and isolation perform their own ownership map and may safely
     * skip when explicit attachments or multiple fallback seats are
     * ambiguous. */
    if (sway_enter_isolated_seat(st)) {
        st->pointer_moved = pointers.count > 0;
        T2K_INFO("sway: isolated %zu touch and %zu pointer device(s) on persistent seat %s",
                 touches.count, pointers.count, T2K_SWAY_MOUSE_SEAT);
        for (size_t i = 0; i < touches.count; i++)
            T2K_INFO("sway: touch device %s", touches.ids[i]);
        for (size_t i = 0; i < pointers.count; i++)
            T2K_INFO("sway: pointer device %s", pointers.ids[i]);
    } else {
        T2K_WARN("sway: input seat isolation skipped safely; original ownership preserved");
    }
    id_list_free(&touches);
    id_list_free(&pointers);
    free(sock);
}

bool t2k_sway_move_host_pointer(struct t2k_sway_state *st)
{
    if (!st || !st->active || st->fd < 0) return false;
    if (st->pointer_moved) return true;
    struct id_list pointers;
    memset(&pointers, 0, sizeof(pointers));
    /* Called once per outer wait-loop tick until the host pointer device
     * appears (the nested Wayland backend can create it only after the
     * toplevel maps and commits a frame). Non-blocking: the outer loop keeps
     * monitoring the inner process while retrying. */
    sway_collect_input_ids(st->fd, NULL, &pointers);
    bool moved = false;
    if (pointers.count > 0) {
        if (!st->modified || st->n_fallback_seats <= 0) {
            /* Initial prepare had no devices; retry full discovered isolation. */
            if (sway_enter_isolated_seat(st)) {
                st->pointer_moved = true;
                moved = true;
                T2K_INFO("sway: moved pointer device(s) to persistent seat %s",
                         T2K_SWAY_MOUSE_SEAT);
                for (size_t i = 0; i < pointers.count; i++)
                    T2K_INFO("sway: pointer device %s", pointers.ids[i]);
            }
        } else {
            /* Helper fallback is already the sole fallback; a newly appeared
             * unassigned host pointer should already be attached to it. */
            if (sway_set_seat_fallback(st->fd, T2K_SWAY_MOUSE_SEAT, true))
                st->pointer_moved = true;
            moved = true;
            T2K_INFO("sway: host pointer device(s) attached to persistent seat %s",
                     T2K_SWAY_MOUSE_SEAT);
        }
    }
    id_list_free(&pointers);
    return moved;
}

int t2k_sway_pin_devices_to_seat(const char *seat,
                                 const char *const *names, size_t n,
                                 int wait_ms)
{
    if (!seat || !*seat || !names || !n) return 0;
    if (n > 16) n = 16;
    char *sock = find_sway_socket();
    if (!sock) return 0;
    int fd = sway_connect(sock);
    free(sock);
    if (fd < 0) return 0;
    bool found[16];
    memset(found, 0, sizeof(found));
    int attached = 0;
    uint64_t deadline = t2k_mono_ms() +
        (wait_ms > 0 ? (uint64_t)wait_ms : 0);
    for (;;) {
        char *reply = sway_ipc_request(fd, T2K_SWAY_IPC_GET_INPUTS, NULL, 0);
        if (reply) {
            char err[128] = "";
            struct json_value *root = json_parse(reply, err, sizeof(err));
            free(reply);
            if (root && root->type == JSON_ARRAY) {
                for (size_t i = 0; i < root->u.array.count; i++) {
                    const struct json_value *dev = root->u.array.items[i];
                    const char *name = json_get_string(dev, "name");
                    const char *ident = json_get_string(dev, "identifier");
                    if (!name || !ident) continue;
                    for (size_t j = 0; j < n; j++) {
                        if (found[j] || strcmp(name, names[j]) != 0)
                            continue;
                        char cmd[512];
                        snprintf(cmd, sizeof(cmd), "seat %s attach %s",
                                 seat, ident);
                        if (sway_run_command(fd, cmd)) {
                            found[j] = true;
                            attached++;
                        }
                    }
                }
            }
            if (root) json_free(root);
        }
        bool all = true;
        for (size_t j = 0; j < n; j++)
            if (!found[j]) all = false;
        if (all || t2k_mono_ms() >= deadline) break;
        usleep(20000);
    }
    close(fd);
    return attached;
}

bool t2k_sway_seat_cursor_set(const char *seat, double x, double y)
{
    if (!seat || !*seat) return false;
    char *sock = find_sway_socket();
    if (!sock) return false;
    int fd = sway_connect(sock);
    free(sock);
    if (fd < 0) return false;
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "seat %s cursor set %.3f %.3f", seat, x, y);
    bool ok = sway_run_command(fd, cmd);
    close(fd);
    return ok;
}

bool t2k_sway_seat_cursor_move(const char *seat, int dx, int dy)
{
    if (!seat || !*seat) return false;
    char *sock = find_sway_socket();
    if (!sock) return false;
    int fd = sway_connect(sock);
    free(sock);
    if (fd < 0) return false;
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "seat %s cursor move %d %d", seat, dx, dy);
    bool ok = sway_run_command(fd, cmd);
    close(fd);
    return ok;
}


static const struct json_value *sway_view_at(const struct json_value *n, double x, double y)
{
    if (!n || n->type != JSON_OBJECT) return NULL;
    const struct json_value *nodes = json_object_get(n, "nodes");
    const struct json_value *floating = json_object_get(n, "floating_nodes");
    const struct json_value *rect = json_object_get(n, "rect");
    const char *type = json_get_string(n, "type");
    const char *app_id = json_get_string(n, "app_id");
    const struct json_value *win = json_object_get(n, "window");
    bool visible = false;
    json_get_bool(n, "visible", &visible);
    double rx = 0, ry = 0, rw = 0, rh = 0;
    if (type && (!strcmp(type, "con") || !strcmp(type, "floating_con")) && visible && rect &&
        ((app_id && *app_id) ||
         (win && win->type == JSON_NUMBER && win->u.number != 0)) &&
        json_get_number(rect, "x", &rx) && json_get_number(rect, "y", &ry) &&
        json_get_number(rect, "width", &rw) && json_get_number(rect, "height", &rh) &&
        rw > 0 && rh > 0) {
        if (x >= rx && x < rx + rw && y >= ry && y < ry + rh)
            return n;
    }
    /* A floating window may cover the focused tiled window. Find the
     * visible target before checking its focus to avoid clicking through. */
    const struct json_value *groups[] = { floating, nodes };
    for (size_t j = 0; j < 2; j++) {
        const struct json_value *group = groups[j];
        if (!group || group->type != JSON_ARRAY) continue;
        for (size_t i = group->u.array.count; i > 0; i--) {
            const struct json_value *view = sway_view_at(group->u.array.items[i - 1], x, y);
            if (view) return view;
        }
    }
    return NULL;
}

static bool sway_point_over_view(double x, double y, bool focused_only)
{
    char *sock = find_sway_socket();
    if (!sock) return !focused_only;
    int fd = sway_connect(sock);
    free(sock);
    if (fd < 0) return !focused_only;
    char *reply = sway_ipc_request(fd, T2K_SWAY_IPC_GET_TREE, NULL, 0);
    close(fd);
    if (!reply) return !focused_only;
    char err[128] = "";
    struct json_value *root = json_parse(reply, err, sizeof(err));
    free(reply);
    if (!root || root->type != JSON_OBJECT) {
        if (root) json_free(root);
        return !focused_only;
    }
    const struct json_value *view = sway_view_at(root, x, y);
    bool focused = false;
    if (view) json_get_bool(view, "focused", &focused);
    bool over = view && (!focused_only || focused);
    json_free(root);
    return over;
}

bool t2k_sway_point_over_view(double x, double y)
{
    return sway_point_over_view(x, y, false);
}

bool t2k_sway_point_over_focused_view(double x, double y)
{
    return sway_point_over_view(x, y, true);
}

bool t2k_sway_restore_socket(const char *sock_path,
                             const char *const *fallback_seats,
                             int n_fallback_seats)
{
    if (!sock_path || !*sock_path) return false;
    int fd = sway_connect(sock_path);
    if (fd < 0) return false;
    bool ok = n_fallback_seats > 0
        ? sway_restore_seat_fallbacks_list(fd, fallback_seats,
                                           n_fallback_seats)
        : sway_restore_seat_fallbacks(fd, T2K_SWAY_DEFAULT_SEAT);
    close(fd);
    return ok;
}

static int sway_output_transform_from_ipc(const char *s)
{
    if (!s || !*s || strcmp(s, "normal") == 0) return 0;
    if (strcmp(s, "180") == 0) return 2;
    /* Sway IPC reports clockwise user-facing transform names, while
     * wl_output_transform enum values are counter-clockwise. */
    if (strcmp(s, "90") == 0) return 3;   /* WL_OUTPUT_TRANSFORM_270 */
    if (strcmp(s, "270") == 0) return 1;  /* WL_OUTPUT_TRANSFORM_90 */
    if (strcmp(s, "flipped") == 0) return 4;
    if (strcmp(s, "flipped-180") == 0) return 6;
    if (strcmp(s, "flipped-90") == 0) return 7;
    if (strcmp(s, "flipped-270") == 0) return 5;
    return 0;
}

static int sway_get_outputs_fd(int fd, struct t2k_sway_output *out, int max)
{
    if (!out || max <= 0) return 0;
    char *reply = sway_ipc_request(fd, T2K_SWAY_IPC_GET_OUTPUTS, NULL, 0);
    if (!reply) return 0;
    char err[128] = "";
    struct json_value *root = json_parse(reply, err, sizeof(err));
    free(reply);
    if (!root || root->type != JSON_ARRAY) {
        if (root) json_free(root);
        return 0;
    }
    int n = 0;
    for (size_t i = 0; i < root->u.array.count && n < max; i++) {
        const struct json_value *o = root->u.array.items[i];
        const char *name = json_get_string(o, "name");
        const struct json_value *rect = json_object_get(o, "rect");
        double rx = 0, ry = 0, rw = 0, rh = 0, scale = 1.0;
        if (!name || !*name || !rect ||
            !json_get_number(rect, "x", &rx) ||
            !json_get_number(rect, "y", &ry) ||
            !json_get_number(rect, "width", &rw) ||
            !json_get_number(rect, "height", &rh))
            continue;
        json_get_number(o, "scale", &scale);
        struct t2k_sway_output *s = &out[n++];
        memset(s, 0, sizeof(*s));
        snprintf(s->name, sizeof(s->name), "%s", name);
        s->x = (int)llround(rx);
        s->y = (int)llround(ry);
        s->width = (int)llround(rw);
        s->height = (int)llround(rh);
        /* Sway IPC rect is already in logical layout coordinates: output
         * scale and transform have been applied to its logical dimensions.
         * Keep the original scale for validation and diagnostics. */
        s->scale = scale > 0.01 ? scale : 1.0;
        s->transform = sway_output_transform_from_ipc(
            json_get_string(o, "transform"));
        json_get_bool(o, "active", &s->active);
        json_get_bool(o, "focused", &s->focused);
    }
    json_free(root);
    return n;
}

int t2k_sway_get_outputs(struct t2k_sway_output *out, int max)
{
    char *sock = find_sway_socket();
    if (!sock) return 0;
    int fd = sway_connect(sock);
    free(sock);
    if (fd < 0) return 0;
    int n = sway_get_outputs_fd(fd, out, max);
    close(fd);
    return n;
}

static int sway_count_visible_views(const struct json_value *n)
{
    if (!n || n->type != JSON_OBJECT) return 0;
    int count = 0;
    const char *type = json_get_string(n, "type");
    const struct json_value *rect = json_object_get(n, "rect");
    const struct json_value *win = json_object_get(n, "window");
    bool visible = false;
    json_get_bool(n, "visible", &visible);
    if (type && (!strcmp(type, "con") || !strcmp(type, "floating_con")) &&
        visible && rect &&
        ((json_get_string(n, "app_id") && *json_get_string(n, "app_id")) ||
         (win && win->type == JSON_NUMBER && win->u.number != 0)))
        count++;
    const struct json_value *groups[] = {
        json_object_get(n, "nodes"), json_object_get(n, "floating_nodes")
    };
    for (size_t g = 0; g < 2; g++) {
        const struct json_value *arr = groups[g];
        if (!arr || arr->type != JSON_ARRAY) continue;
        for (size_t i = 0; i < arr->u.array.count; i++)
            count += sway_count_visible_views(arr->u.array.items[i]);
    }
    return count;
}

bool t2k_sway_session_locked(void)
{
    char *sock = find_sway_socket();
    if (!sock) return false;
    int fd = sway_connect(sock);
    free(sock);
    if (fd < 0) return false;
    /* With a session lock active, Sway sets seat focus to NULL while the
     * locked output still retains visible views underneath.  Require both
     * conditions so an empty workspace with no focus is not misclassified. */
    bool locked = false;
    char *reply = sway_ipc_request(fd, T2K_SWAY_IPC_GET_SEATS, NULL, 0);
    if (reply) {
        char err[128] = "";
        struct json_value *root = json_parse(reply, err, sizeof(err));
        free(reply);
        if (root && root->type == JSON_ARRAY && root->u.array.count > 0) {
            bool all_zero = true;
            for (size_t i = 0; i < root->u.array.count; i++) {
                double focus = 0;
                if (!json_get_number(root->u.array.items[i], "focus", &focus) ||
                    focus != 0) {
                    all_zero = false;
                    break;
                }
            }
            if (all_zero) {
                char *treply = sway_ipc_request(fd, T2K_SWAY_IPC_GET_TREE, NULL, 0);
                if (treply) {
                    char terr[128] = "";
                    struct json_value *troot = json_parse(treply, terr, sizeof(terr));
                    free(treply);
                    if (troot && sway_count_visible_views(troot) > 0)
                        locked = true;
                    if (troot) json_free(troot);
                }
            }
        }
        if (root) json_free(root);
    }
    close(fd);
    return locked;
}

/* Follow the compositor's session, even when touch2key was started via SSH.
 * /proc/PID/sessionid is an audit ID and need not match a logind ID. */
struct sd_login_monitor;
struct t2k_session_watch {
    void *lib;
    char *id;
    int (*active)(const char *);
    struct sd_login_monitor *monitor;
    int (*flush)(struct sd_login_monitor *);
    struct sd_login_monitor *(*unref)(struct sd_login_monitor *);
    int monitor_fd, vt_fd;
    unsigned vt;
};

void t2k_session_watch_close(struct t2k_session_watch *w)
{
    if (!w) return;
    if (w->monitor) w->unref(w->monitor);
    if (w->vt_fd >= 0) close(w->vt_fd);
    if (w->lib) dlclose(w->lib);
    free(w->id);
    free(w);
}

struct t2k_session_watch *t2k_session_watch_open(int display_fd)
{
    struct ucred peer;
    socklen_t len = sizeof(peer);
    if (getsockopt(display_fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) < 0 ||
        peer.pid <= 0) return NULL;

    struct t2k_session_watch *w = calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->monitor_fd = w->vt_fd = -1;
    w->lib = dlopen("libsystemd.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!w->lib) goto unavailable;
    int (*get_session)(pid_t, char **) = dlsym(w->lib, "sd_pid_get_session");
    w->active = dlsym(w->lib, "sd_session_is_active");
    if (!get_session || !w->active ||
        get_session(peer.pid, &w->id) < 0 || !w->id) goto unavailable;

    int (*create)(const char *, struct sd_login_monitor **) =
        dlsym(w->lib, "sd_login_monitor_new");
    int (*get_fd)(struct sd_login_monitor *) = dlsym(w->lib, "sd_login_monitor_get_fd");
    w->flush = dlsym(w->lib, "sd_login_monitor_flush");
    w->unref = dlsym(w->lib, "sd_login_monitor_unref");
    if (create && get_fd && w->flush && w->unref &&
        create("session", &w->monitor) >= 0)
        w->monitor_fd = get_fd(w->monitor);

    /* The kernel VT notification can precede logind. Headless and remote
     * sessions have no VT and must not follow the physical console. */
    int (*get_vt)(const char *, unsigned *) = dlsym(w->lib, "sd_session_get_vt");
    if (get_vt && get_vt(w->id, &w->vt) >= 0 && w->vt)
        w->vt_fd = open("/sys/class/tty/tty0/active", O_RDONLY | O_CLOEXEC);
    T2K_INFO("session watch: compositor=%d session=%s vt=%u monitor=%d",
             (int)peer.pid, w->id, w->vt, w->monitor_fd >= 0);
    return w;
unavailable:
    t2k_session_watch_close(w);
    T2K_INFO("session watch: no logind session for compositor, using render checks");
    return NULL;
}

int t2k_session_monitor_fd(const struct t2k_session_watch *w)
{
    return w ? w->monitor_fd : -1;
}

int t2k_session_vt_fd(const struct t2k_session_watch *w)
{
    return w ? w->vt_fd : -1;
}

bool t2k_sway_session_active(struct t2k_session_watch *w)
{
    if (!w) return true;
    if (w->monitor_fd >= 0 && w->flush(w->monitor) < 0)
        w->monitor_fd = -1;
    if (w->vt_fd >= 0) {
        char name[32];
        ssize_t n = pread(w->vt_fd, name, sizeof(name) - 1, 0);
        unsigned vt;
        if (n > 0) name[n] = '\0';
        if (n <= 0 || sscanf(name, "tty%u", &vt) != 1) {
            close(w->vt_fd);
            w->vt_fd = -1;
        } else if (vt != w->vt) {
            return false;
        }
    }
    /* Once identified, a missing or unreadable session cannot grant input. */
    return w->active(w->id) > 0;
}

bool t2k_sway_cleanup(struct t2k_sway_state *st)
{
    if (!st || !st->active) return true;
    bool ok = true;
    if (st->modified && st->fd >= 0) {
        if (st->n_fallback_seats > 0) {
            const char *seats[T2K_MAX_FALLBACK_SEATS];
            for (int i = 0; i < st->n_fallback_seats; i++)
                seats[i] = st->fallback_seats[i];
            ok = sway_restore_seat_fallbacks_list(st->fd, seats,
                                                  st->n_fallback_seats);
        } else {
            ok = sway_restore_seat_fallbacks(st->fd, st->fallback_seat);
        }
        if (ok)
            T2K_INFO("sway: restored input seats without destroying persistent seat %s",
                     T2K_SWAY_MOUSE_SEAT);
        else
            T2K_WARN("sway: failed to restore input seat fallbacks");
    }
    if (st->fd >= 0) close(st->fd);
    st->fd = -1;
    st->active = false;
    st->modified = false;
    st->pointer_moved = false;
    st->fallback_seat[0] = '\0';
    st->n_fallback_seats = 0;
    return ok;
}
