/* Virtual keyboard/gamepad outputs, USBIP helper backends, reference counting.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_OUTPUT_H
#define T2K_OUTPUT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <linux/input-event-codes.h>
#include "config.h"
#include "semantics.h"
#include "usbip.h"
#include "worker.h"

#define T2K_MAX_REC 16384
#define T2K_MAX_GAMEPADS T2K_MAX_CONTROLLERS

enum t2k_pad_backend {
    T2K_PAD_BACKEND_NONE = 0,
    T2K_PAD_BACKEND_UINPUT,
    T2K_PAD_BACKEND_USBIP
};

struct t2k_pad_output {
    enum t2k_pad_backend backend;
    char type[16];
    char backend_name[24];
    int pad_fd;
    int helper_pid;
    int helper_w;
    int helper_r;
    int vhci_port;
    struct t2k_usbip_reader helper_reader;
    bool dead;
    int key_ref[KEY_CNT];
    int trigger_ref[2];
    int hat_count[4];
    int analog_dpad_x, analog_dpad_y;
    int hat_x, hat_y;
    int joy_x, joy_y, joy_rx, joy_ry;
    uint32_t usb_buttons;
    struct t2k_usbip_state usb_state;
    uint64_t rumble_updates;
    uint8_t rumble_left, rumble_right;
};

struct t2k_out_rec {
    uint64_t ts_ms;
    int dev;    /* 0 = keyboard, 1 = pad0, 2 = mouse, 3+ = pad1+ */
    int type;
    int code;
    int value;
};

struct t2k_outputs {
    int kbd_fd;
    int pad_fd; /* mirror of pads[0].pad_fd for diagnostics/tests */
    int n_pads;
    struct t2k_pad_output pads[T2K_MAX_GAMEPADS];
    struct t2k_worker *worker;
    const struct t2k_config *cfg;
    int key_ref[KEY_CNT];
    int mouse_ref[3];
    bool usbip_loaded_vhci;
    bool usbip_loaded_core;
    bool record_only;
    bool opened;
    /* recording for tests */
    struct t2k_out_rec rec[T2K_MAX_REC];
    int nrec;
    int errors;
};

/* Convenience wrapper: defaults to one Xbox uinput pad when cfg is NULL. */
int t2k_outputs_open(struct t2k_outputs *o, struct t2k_worker *worker,
                     bool record_only, char *err, size_t errlen);
int t2k_outputs_open_cfg(struct t2k_outputs *o, const struct t2k_config *cfg,
                         struct t2k_worker *worker, bool record_only,
                         char *err, size_t errlen);
/* Reconcile gamepad outputs with next without touching keyboard, mouse or
 * worker. The caller releases active actions first. Unchanged pads are kept,
 * replacements are opened before old devices are closed, and failure leaves
 * all existing outputs untouched. out->cfg is not reassigned; after success
 * the caller copies next into the original config storage. */
int t2k_outputs_reconfigure(struct t2k_outputs *o, const struct t2k_config *next,
                            char *err, size_t errlen);
void t2k_outputs_close(struct t2k_outputs *o);
void t2k_outputs_acquire(struct t2k_outputs *o, const struct action_spec *a);
void t2k_outputs_release(struct t2k_outputs *o, const struct action_spec *a);
void t2k_outputs_key_press(struct t2k_outputs *o, int keycode);
void t2k_outputs_key_release(struct t2k_outputs *o, int keycode);
void t2k_outputs_set_joystick(struct t2k_outputs *o, const struct action_spec *a, int x, int y);
bool t2k_outputs_get_joystick(const struct t2k_outputs *o, const struct action_spec *a,
                              int *x, int *y);
void t2k_outputs_set_analog_dpad(struct t2k_outputs *o, const struct action_spec *a, int dx, int dy);
void t2k_outputs_release_all(struct t2k_outputs *o);
void t2k_outputs_release_all_keep_joysticks(struct t2k_outputs *o);
bool t2k_outputs_poll(struct t2k_outputs *o);
bool t2k_outputs_healthy(const struct t2k_outputs *o);
int t2k_outputs_rec_count(const struct t2k_outputs *o);
void t2k_outputs_rec_clear(struct t2k_outputs *o);

#endif
