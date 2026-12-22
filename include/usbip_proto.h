/* touch2key USBIP helper <-> main process protocol.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_USBIP_PROTO_H
#define T2K_USBIP_PROTO_H

#include <stdint.h>

#define T2K_USBIP_PROTO_VERSION 1

enum t2k_usbip_msg_type {
    T2K_USBIP_MSG_READY = 1,
    T2K_USBIP_MSG_ERROR = 2,
    T2K_USBIP_MSG_STATE = 3,
    T2K_USBIP_MSG_RUMBLE = 4
};

#pragma pack(push, 1)
struct t2k_usbip_msg_hdr {
    uint32_t type;
    uint32_t length;
};

struct t2k_usbip_ready_msg {
    uint32_t port;
    uint32_t busnum;
    uint32_t devnum;
    uint32_t speed;
    uint32_t pid;
    char profile[16];
};

struct t2k_usbip_error_msg {
    char text[128];
};

/* Semantic gamepad state: sticks are -32768..32767 (right/down positive),
 * triggers 0..255, hat 0=N,1=NE,2=E,3=SE,4=S,5=SW,6=W,7=NW,8=neutral. */
struct t2k_usbip_state {
    int16_t lx, ly, rx, ry;
    uint8_t lt, rt;
    uint8_t hat;
    uint8_t reserved;
    uint32_t buttons;
};

struct t2k_usbip_rumble_msg {
    uint8_t left;
    uint8_t right;
    uint8_t valid;
    uint8_t reserved;
};
#pragma pack(pop)

enum t2k_pad_button_bits {
    T2K_PAD_BTN_SOUTH = 1u << 0,
    T2K_PAD_BTN_EAST = 1u << 1,
    T2K_PAD_BTN_WEST = 1u << 2,
    T2K_PAD_BTN_NORTH = 1u << 3,
    T2K_PAD_BTN_LB = 1u << 4,
    T2K_PAD_BTN_RB = 1u << 5,
    T2K_PAD_BTN_LT = 1u << 6,
    T2K_PAD_BTN_RT = 1u << 7,
    T2K_PAD_BTN_BACK = 1u << 8,
    T2K_PAD_BTN_START = 1u << 9,
    T2K_PAD_BTN_GUIDE = 1u << 10,
    T2K_PAD_BTN_L3 = 1u << 11,
    T2K_PAD_BTN_R3 = 1u << 12,
    T2K_PAD_BTN_TOUCHPAD = 1u << 13,
    T2K_PAD_BTN_MISC1 = 1u << 14
};

#define T2K_USBIP_HAT_NONE 8

#endif
