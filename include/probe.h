/* Runtime capability probing: touchscreen, uinput, layer-shell, backends.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_PROBE_H
#define T2K_PROBE_H

#include <stdbool.h>
#include <stddef.h>

struct t2k_touchscreen_info {
    bool found;
    bool accessible;
    bool protocol_b;
    char devnode[128];
    char name[128];
    int abs_min_x, abs_max_x, abs_min_y, abs_max_y;
    int slot_count;
    char error[256];
};

enum t2k_backend {
    T2K_BACKEND_AUTO = 0,
    T2K_BACKEND_NATIVE,
    T2K_BACKEND_NESTED_GAMESCOPE,
    T2K_BACKEND_NESTED_SWAY,
    T2K_BACKEND_UNAVAILABLE
};

struct t2k_probe_result {
    struct t2k_touchscreen_info ts;
    bool uinput_available;
    char uinput_error[256];
    bool layer_shell_available;
    bool layer_shell_has_required;
    char layer_shell_detail[256];
    bool gamescope_installed;
    bool gamescope_meets_min;
    char gamescope_version[64];
    bool sway_installed;
    char sway_version[64];
    int outer_w, outer_h;
};

/* Probe touchscreen via udev ID_INPUT_TOUCHSCREEN; if override_devnode is
 * non-NULL (test/diagnostic only), probe that node directly. */
int t2k_probe_touchscreen(struct t2k_touchscreen_info *info, const char *override_devnode);
void t2k_probe_uinput(bool *available, char *err, size_t errlen);
void t2k_probe_layer_shell(const char *display_name, bool *available,
                           bool *has_required, char *detail, size_t detail_len);
int t2k_query_output_size(const char *display_name, int *w, int *h);
void t2k_detect_gamescope(bool *installed, bool *meets_min, char *version, size_t vlen);
void t2k_detect_sway(bool *installed, char *version, size_t vlen);
void t2k_probe_all(struct t2k_probe_result *r, const char *touchscreen_override);
enum t2k_backend t2k_select_backend(enum t2k_backend requested,
                                    const struct t2k_probe_result *r,
                                    char *reason, size_t reason_len);
const char *t2k_backend_name(enum t2k_backend b);
/* Parse backend name from CLI; returns 0 on success. */
int t2k_parse_backend(const char *name, enum t2k_backend *out);

#endif
