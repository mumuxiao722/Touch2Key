/* Virtual keyboard/gamepad outputs, output reference counting and combo tokens.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_OUTPUT_H
#define T2K_OUTPUT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <linux/input-event-codes.h>
#include "semantics.h"
#include "worker.h"

#define T2K_MAX_REC 16384

struct t2k_out_rec {
    uint64_t ts_ms;
    int dev;    /* 0 = keyboard, 1 = gamepad, 2 = mouse IPC */
    int type;
    int code;
    int value;
};

struct t2k_outputs {
    int kbd_fd;
    int pad_fd;
    struct t2k_worker *worker;
    bool record_only;
    bool opened;
    /* recording for tests */
    struct t2k_out_rec rec[T2K_MAX_REC];
    int nrec;
    /* reference counts */
    int key_ref[KEY_CNT];
    int pad_key_ref[KEY_CNT];
    int mouse_ref[3];
    int trigger_ref[2]; /* ABS_Z, ABS_RZ */
    int hat_count[4];   /* up, down, left, right */
    int analog_dpad_x, analog_dpad_y;
    int hat_x, hat_y;
    int joy_x, joy_y, joy_rx, joy_ry;
    int errors;
};

int t2k_outputs_open(struct t2k_outputs *o, struct t2k_worker *worker,
                     bool record_only, char *err, size_t errlen);
void t2k_outputs_close(struct t2k_outputs *o);
void t2k_outputs_acquire(struct t2k_outputs *o, const struct action_spec *a);
void t2k_outputs_release(struct t2k_outputs *o, const struct action_spec *a);
void t2k_outputs_key_press(struct t2k_outputs *o, int keycode);
void t2k_outputs_key_release(struct t2k_outputs *o, int keycode);
void t2k_outputs_set_joystick(struct t2k_outputs *o, const struct action_spec *a, int x, int y);
void t2k_outputs_set_analog_dpad(struct t2k_outputs *o, int dx, int dy);
void t2k_outputs_release_all(struct t2k_outputs *o);
int t2k_outputs_rec_count(const struct t2k_outputs *o);
void t2k_outputs_rec_clear(struct t2k_outputs *o);

#endif
