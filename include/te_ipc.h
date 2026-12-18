/* touch2key TouchpadEmulator controlled worker IPC
 * SPDX-License-Identifier: GPL-2.0-or-later
 * (derived from TouchpadEmulator by Adam Honse / CalcProgrammer1)
 */
#ifndef TOUCH2KEY_TE_IPC_H
#define TOUCH2KEY_TE_IPC_H

#include <stdint.h>

#define TE_IPC_MAGIC 0x5445324bu /* "TE2K" */

enum te_msg_type {
    TE_MSG_CONFIG       = 1, /* rotation, max_x, max_y */
    TE_MSG_SLOT_DOWN    = 2, /* slot, x, y */
    TE_MSG_SLOT_MOVE    = 3, /* slot, x, y */
    TE_MSG_SLOT_UP      = 4, /* slot */
    TE_MSG_SLOT_CANCEL  = 5, /* slot */
    TE_MSG_MOUSE_BUTTON = 6, /* x=button code, value=press(1)/release(0) */
    TE_MSG_SHUTDOWN     = 7,
};

struct te_msg {
    uint32_t magic;
    uint32_t type;
    int32_t slot;
    int32_t x;
    int32_t y;
    int32_t value;
    int32_t rotation;
    int32_t max_x;
    int32_t max_y;
    int32_t pad;
};

#endif
