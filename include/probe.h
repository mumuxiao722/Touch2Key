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
    T2K_BACKEND_SWAY,
    T2K_BACKEND_NESTED_LABWC,
    T2K_BACKEND_UNAVAILABLE
};

struct t2k_probe_result {
    struct t2k_touchscreen_info ts;
    bool uinput_available;
    char uinput_error[256];
    bool layer_shell_available;
    bool layer_shell_has_required;
    bool virtual_pointer_available;
    char layer_shell_detail[256];
    bool sway_available;
    bool labwc_installed;
    char labwc_version[64];
    int outer_w, outer_h;
    int outer_mode_w, outer_mode_h;
    int outer_scale;
    /* USBIP gamepad backend capability */
    bool usbip_available;
    bool usbip_vhci;
    bool usbip_vhci_loaded;
    bool usbip_vhci_module_file;
    bool usbip_core_loaded;
    bool usbip_core_module_file;
    bool usbip_loadable;
    bool usbip_privileged;
    bool usbip_pkexec;
    bool usbip_helper;
    int usbip_free_ports;
    char usbip_helper_path[512];
    char usbip_sysfs[256];
    char usbip_detail[256];
};

/* Outer compositor output information.
 * logical_w/h is the host compositor's logical output size (xdg-output when
 * available, otherwise mode/scale); mode_w/h is the physical pixel mode in
 * screen orientation, suitable as an inner nested compositor target mode. */
struct t2k_output_info {
    int logical_w, logical_h;
    int mode_w, mode_h;
    int scale;
    bool has_xdg_output;
    bool has_viewporter;
};

/* Probe touchscreen via udev ID_INPUT_TOUCHSCREEN; if override_devnode is
 * non-NULL (test/diagnostic only), probe that node directly. */
int t2k_probe_touchscreen(struct t2k_touchscreen_info *info, const char *override_devnode);
void t2k_probe_uinput(bool *available, char *err, size_t errlen);
void t2k_probe_layer_shell(const char *display_name, bool *available,
                           bool *has_required, bool *virtual_pointer,
                           char *detail, size_t detail_len);
int t2k_query_output_info(const char *display_name, struct t2k_output_info *out);
int t2k_query_output_size(const char *display_name, int *w, int *h);
void t2k_detect_labwc(bool *installed, char *version, size_t vlen);
void t2k_probe_all(struct t2k_probe_result *r, const char *touchscreen_override);
enum t2k_backend t2k_select_backend(enum t2k_backend requested,
                                    const struct t2k_probe_result *r,
                                    char *reason, size_t reason_len);
const char *t2k_backend_name(enum t2k_backend b);
/* Parse backend name from CLI; returns 0 on success. */
int t2k_parse_backend(const char *name, enum t2k_backend *out);

#endif
