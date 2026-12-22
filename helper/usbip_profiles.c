/* Input-only USBIP gamepad profiles for touch2key.
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Device descriptors and report formats are based on the input-only
 * personas from the MIT-licensed GKMD fork (https://github.com/4zyz4/GKMD,
 * derived from https://github.com/hifihedgehog/HIDMaestro v1.5.1).
 * See helper/LICENSE.GKMD and README.md ("Third-party projects and licenses").
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "usbip_profiles.h"
#include "sony_features.h"
#include "usbip_device.h"
#include "usbip_protocol_definitions.h"
#include <ctype.h>
#include <linux/usb/ch9.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum profile_type {
    PROF_XBOX = 0,
    PROF_PS4,
    PROF_PS5,
    PROF_SWITCH
};

#define MAX_REPLIES 16
#define SW_FULL_SIZE 64
#define SW_SIMPLE_SIZE 12
#define SW_BODY_SIZE 48

struct sw_frame {
    uint8_t data[SW_FULL_SIZE];
    uint8_t len;
};

struct t2k_usbip_dev {
    enum profile_type profile;
    usbip_device_t udev;
    char busid[32];
    uint8_t device_desc[64];
    uint8_t config_desc[512];
    uint8_t report_desc[600];
    uint8_t hid_class_desc[16];
    uint8_t langid_desc[4];
    uint8_t vendor_response[32];
    size_t device_desc_len, config_desc_len, report_desc_len, hid_class_len, vendor_len;
    usb_string_t strings[5];
    uint8_t input_ep;
    uint8_t output_ep;
    bool has_hid;
    bool has_switch;
    bool has_sony;
    bool has_xbox_vendor;

    pthread_mutex_t state_lock;
    struct t2k_usbip_state state;
    bool configured;
    uint8_t ps_seq;
    uint8_t last_report[SW_FULL_SIZE];
    int last_report_len;

    pthread_mutex_t tx_lock;
    bool sw_reply_wait;
    struct sw_frame sw_replies[MAX_REPLIES];
    int sw_head, sw_tail;
    int sw_mode;
    int sw_timer;
    bool sw_imu;
    uint64_t sw_last_stream_ms;
    uint8_t sw_body[SW_BODY_SIZE];
    uint8_t sw_simple[SW_SIMPLE_SIZE];
    uint8_t sw_full[SW_FULL_SIZE];

    t2k_usbip_rumble_cb rumble_cb;
    void *rumble_ud;
    uint8_t last_left, last_right;
    bool have_last_rumble;
};

static struct t2k_usbip_dev *g_dev;

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t hex_decode(const char *hex, uint8_t *out, size_t outcap)
{
    size_t n = 0;
    const char *p = hex;
    while (*p && n < outcap) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!p[0] || !p[1]) break;
        int a = hex_nibble(p[0]);
        int b = hex_nibble(p[1]);
        if (a < 0 || b < 0) break;
        out[n++] = (uint8_t)((a << 4) | b);
        p += 2;
    }
    return n;
}

static const char *const XBOX_DEV =
    "12010002FFFFFF085E048E02140101020301";
static const char *const XBOX_CFG =
    "09029900040100C0FA0904000002FF5D0100112100010125811400000000130108000007"
    "058103200004070501032000080904010004FF5D03001B21000101018240010220168300"
    "000000000016030000000000000705820320000207050203200004070583032000400705"
    "03032000100904020001FF5D0200092100010122840700070584032000100904030000FF"
    "FD1304064100010103";
static const char *const XBOX_VENDOR =
    "0014FFFFFFFFFF7FFF7FFF7FFF7FFFFFFFFF0000";

static const char *const PS4_DEV =
    "12010002000000404C05CC09000101020301";
static const char *const PS4_CFG =
    "09022900010100C0FA09040000020300000009211101000122FB0107058403400005"
    "07050303400005";
static const char *const PS4_REPORT =
    "05010905a10185010930093109320935150026ff007508950481020939150025073500"
    "463b016514750495018142650005091901290e150025017501950e81020600ff092075"
    "0695011500257f8102050109330934150026ff007508950281020600ff092195368102"
    "85050922951f9102850409239524b102850209249524b102850809259503b102851009"
    "269504b102851109279502b10285120602ff0921950fb102851309229516b102851406"
    "05ff09209510b10285150921952cb1020680ff858009209506b102858109219506b102"
    "858209229505b102858309239501b102858409249504b102858509259506b102858609"
    "269506b102858709279523b10285880928953fb102858909299502b102859009309505"
    "b102859109319503b102859209329503b10285930933950cb10285940934953fb10285"
    "a009409506b10285a109419501b10285a209429501b10285a309439530b10285a40944"
    "950db10285f00947953fb10285f10948953fb10285f20949950fb10285a7094a9501b1"
    "0285a8094b9501b10285a9094c9508b10285aa094e9501b10285ab094f9539b10285ac"
    "09509539b10285ad0951950bb10285ae09529501b10285af09539502b10285b0095495"
    "3fb10285e009579502b10285b30955953fb10285b40955953fb10285b50956953fb102"
    "85d00958953fb10285d40959953fb102c0";

static const char *const PS5_DEV =
    "12010002000000404C05E60C000101020001";
static const char *const PS5_CFG =
    "09022900010100C0FA09040000020300000009211101000122110107058403400006"
    "07050303400006";
static const char *const PS5_REPORT =
    "05010905a1018501093009310932093509330934150026ff007508950681020600ff0920"
    "9501810205010939150025073500463b016514750495018142650005091901290f150025"
    "017501950f81020600ff0921950d81020600ff0922150026ff0075089534810285020923"
    "952f9102850509339528b10285080934952fb102850909249513b102850a0925951ab102"
    "85200926953fb102852109279504b10285220940953fb10285800928953fb10285810929"
    "953fb1028582092a9509b1028583092b953fb1028584092c953fb1028585092d9502b102"
    "85a0092e9501b10285e0092f953fb10285f00930953fb10285f10931953fb10285f20932"
    "950fb10285f40935953fb10285f509369503b102c0";

static const char *const SWITCH_DEV =
    "12010002000000407E050920000201020301";
static const char *const SWITCH_CFG =
    "0902290001010080320904000002030000000921110100012295000705810340000807"
    "050103400008";
static const char *const SWITCH_REPORT =
    "05010905a101853f0509190129101500250175019510810205010939150025073500463b"
    "0165147504950181427504950181030501093009310933093416000027ffff0000751095"
    "0481020600ff090185307508953f8103090285217508953f8103090385817508953f8103"
    "090485017508953f9183090585107508953f9183090685807508953f9183090785827508"
    "953f9183c0";

static uint8_t axis_u8(int16_t v)
{
    long t = ((long)v + 32768L) * 255L + 32767L;
    t /= 65535L;
    if (t < 0) t = 0;
    if (t > 255) t = 255;
    return (uint8_t)t;
}

static uint16_t switch_axis12(int16_t v, bool invert)
{
    double centered = (double)v / 32767.0;
    if (centered > 1.0) centered = 1.0;
    if (centered < -1.0) centered = -1.0;
    if (invert) centered = -centered;
    long raw = 0x800 + lround(centered * 0x600);
    if (raw < 0) raw = 0;
    if (raw > 0xfff) raw = 0xfff;
    return (uint16_t)raw;
}

static void pack_switch_stick(uint8_t *body, int off, uint16_t x, uint16_t y)
{
    body[off + 0] = (uint8_t)(x & 0xff);
    body[off + 1] = (uint8_t)(((x >> 8) & 0x0f) | ((y & 0x0f) << 4));
    body[off + 2] = (uint8_t)(y >> 4);
}

static void copy_state(struct t2k_usbip_dev *dev, struct t2k_usbip_state *out)
{
    pthread_mutex_lock(&dev->state_lock);
    *out = dev->state;
    pthread_mutex_unlock(&dev->state_lock);
}

static void build_ps_report(struct t2k_usbip_dev *dev, uint8_t out[SW_FULL_SIZE])
{
    struct t2k_usbip_state st;
    copy_state(dev, &st);
    memset(out, 0, SW_FULL_SIZE);
    out[0] = 0x01;

    bool lt = (st.buttons & T2K_PAD_BTN_LT) || st.lt > 0;
    bool rt = (st.buttons & T2K_PAD_BTN_RT) || st.rt > 0;
    uint8_t face = 0;
    if (st.buttons & T2K_PAD_BTN_WEST) face |= 1u << 0;
    if (st.buttons & T2K_PAD_BTN_SOUTH) face |= 1u << 1;
    if (st.buttons & T2K_PAD_BTN_EAST) face |= 1u << 2;
    if (st.buttons & T2K_PAD_BTN_NORTH) face |= 1u << 3;
    uint8_t mid = 0;
    if (st.buttons & T2K_PAD_BTN_LB) mid |= 1u << 0;
    if (st.buttons & T2K_PAD_BTN_RB) mid |= 1u << 1;
    if (lt) mid |= 1u << 2;
    if (rt) mid |= 1u << 3;
    if (st.buttons & T2K_PAD_BTN_BACK) mid |= 1u << 4;
    if (st.buttons & T2K_PAD_BTN_START) mid |= 1u << 5;
    if (st.buttons & T2K_PAD_BTN_L3) mid |= 1u << 6;
    if (st.buttons & T2K_PAD_BTN_R3) mid |= 1u << 7;
    uint8_t hi = 0;
    if (st.buttons & T2K_PAD_BTN_GUIDE) hi |= 1u << 0;
    if (st.buttons & T2K_PAD_BTN_TOUCHPAD) hi |= 1u << 1;
    if (st.buttons & T2K_PAD_BTN_MISC1) hi |= 1u << 2;
    uint8_t hat = st.hat <= 8 ? st.hat : 8;

    if (dev->profile == PROF_PS5) {
        out[1] = axis_u8(st.lx);
        out[2] = axis_u8(st.ly);
        out[3] = axis_u8(st.rx);
        out[4] = axis_u8(st.ry);
        out[5] = st.lt;
        out[6] = st.rt;
        out[7] = ++dev->ps_seq;
        out[8] = (uint8_t)((face << 4) | (hat & 0x0f));
        out[9] = mid;
        out[10] = hi;
    } else {
        out[1] = axis_u8(st.lx);
        out[2] = axis_u8(st.ly);
        out[3] = axis_u8(st.rx);
        out[4] = axis_u8(st.ry);
        out[5] = (uint8_t)((face << 4) | (hat & 0x0f));
        out[6] = mid;
        out[7] = hi;
        out[8] = st.lt;
        out[9] = st.rt;
    }
}

static void build_xbox_report(struct t2k_usbip_dev *dev, uint8_t *out, size_t *len)
{
    struct t2k_usbip_state st;
    copy_state(dev, &st);
    memset(out, 0, 20);
    out[0] = 0x00;
    out[1] = 0x14;

    uint16_t xb = 0;
    if (st.buttons & T2K_PAD_BTN_SOUTH) xb |= 0x1000; /* A */
    if (st.buttons & T2K_PAD_BTN_EAST) xb |= 0x2000;  /* B */
    if (st.buttons & T2K_PAD_BTN_WEST) xb |= 0x4000;  /* X */
    if (st.buttons & T2K_PAD_BTN_NORTH) xb |= 0x8000; /* Y */
    if (st.buttons & T2K_PAD_BTN_LB) xb |= 0x0100;
    if (st.buttons & T2K_PAD_BTN_RB) xb |= 0x0200;
    if (st.buttons & T2K_PAD_BTN_GUIDE) xb |= 0x0400;
    if (st.buttons & T2K_PAD_BTN_BACK) xb |= 0x0020;
    if (st.buttons & T2K_PAD_BTN_START) xb |= 0x0010;
    if (st.buttons & T2K_PAD_BTN_L3) xb |= 0x0040;
    if (st.buttons & T2K_PAD_BTN_R3) xb |= 0x0080;
    switch (st.hat) {
    case 0: xb |= 0x0001; break;
    case 1: xb |= 0x0001 | 0x0008; break;
    case 2: xb |= 0x0008; break;
    case 3: xb |= 0x0002 | 0x0008; break;
    case 4: xb |= 0x0002; break;
    case 5: xb |= 0x0002 | 0x0004; break;
    case 6: xb |= 0x0004; break;
    case 7: xb |= 0x0001 | 0x0004; break;
    default: break;
    }
    out[2] = (uint8_t)(xb & 0xff);
    out[3] = (uint8_t)(xb >> 8);
    out[4] = st.lt;
    out[5] = st.rt;
    out[6] = (uint8_t)((uint16_t)st.lx & 0xff);
    out[7] = (uint8_t)((uint16_t)st.lx >> 8);
    /* xpad360_process_packet bitwise-inverts Y/RY; send inverted raw value
     * so Linux ABS_Y/RY follow the common right/down-positive convention. */
    uint16_t y_raw = (uint16_t)~(uint16_t)st.ly;
    uint16_t ry_raw = (uint16_t)~(uint16_t)st.ry;
    out[8] = (uint8_t)(y_raw & 0xff);
    out[9] = (uint8_t)(y_raw >> 8);
    out[10] = (uint8_t)((uint16_t)st.rx & 0xff);
    out[11] = (uint8_t)((uint16_t)st.rx >> 8);
    out[12] = (uint8_t)(ry_raw & 0xff);
    out[13] = (uint8_t)(ry_raw >> 8);
    *len = 20;
}

static void build_switch_body(struct t2k_usbip_dev *dev, uint8_t body[SW_BODY_SIZE])
{
    struct t2k_usbip_state st;
    copy_state(dev, &st);
    memset(body, 0, SW_BODY_SIZE);
    uint8_t n0 = 0, n1 = 0, n2 = 0;
    if (st.buttons & T2K_PAD_BTN_WEST) n0 |= 0x01;
    if (st.buttons & T2K_PAD_BTN_NORTH) n0 |= 0x02;
    if (st.buttons & T2K_PAD_BTN_SOUTH) n0 |= 0x04;
    if (st.buttons & T2K_PAD_BTN_EAST) n0 |= 0x08;
    if (st.buttons & T2K_PAD_BTN_RB) n0 |= 0x40;
    if (st.buttons & T2K_PAD_BTN_LB) n2 |= 0x40;
    bool lt = (st.buttons & T2K_PAD_BTN_LT) || st.lt > 0;
    bool rt = (st.buttons & T2K_PAD_BTN_RT) || st.rt > 0;
    if (rt) n0 |= 0x80;
    if (lt) n2 |= 0x80;
    if (st.buttons & T2K_PAD_BTN_BACK) n1 |= 0x01;
    if (st.buttons & T2K_PAD_BTN_START) n1 |= 0x02;
    if (st.buttons & T2K_PAD_BTN_R3) n1 |= 0x04;
    if (st.buttons & T2K_PAD_BTN_L3) n1 |= 0x08;
    if (st.buttons & T2K_PAD_BTN_GUIDE) n1 |= 0x10;
    if (st.buttons & T2K_PAD_BTN_MISC1) n1 |= 0x20;
    switch (st.hat) {
    case 0: n2 |= 0x02; break;
    case 1: n2 |= 0x02 | 0x04; break;
    case 2: n2 |= 0x04; break;
    case 3: n2 |= 0x04 | 0x01; break;
    case 4: n2 |= 0x01; break;
    case 5: n2 |= 0x01 | 0x08; break;
    case 6: n2 |= 0x08; break;
    case 7: n2 |= 0x08 | 0x02; break;
    default: break;
    }
    body[2] = n0;
    body[3] = n1;
    body[4] = n2;
    pack_switch_stick(body, 5, switch_axis12(st.lx, false), switch_axis12(st.ly, true));
    pack_switch_stick(body, 8, switch_axis12(st.rx, false), switch_axis12(st.ry, true));
}

static uint16_t scale_switch_stick(uint16_t value12, bool invert)
{
    int defl = (int)value12 - 0x800;
    if (invert) defl = -defl;
    int scaled = 32768 + defl * 32768 / 0x600;
    if (scaled < 0) scaled = 0;
    if (scaled > 65535) scaled = 65535;
    return (uint16_t)scaled;
}

static void build_switch_simple(const uint8_t body[SW_BODY_SIZE], uint8_t f[SW_SIMPLE_SIZE])
{
    memset(f, 0, SW_SIMPLE_SIZE);
    f[0] = 0x3f;
    uint8_t n0 = body[2], n1 = body[3], n2 = body[4];
    uint8_t b1 = 0, b2 = 0, hat = 8;
    if (n0 & 0x04) b1 |= 0x01;
    if (n0 & 0x08) b1 |= 0x02;
    if (n0 & 0x01) b1 |= 0x04;
    if (n0 & 0x02) b1 |= 0x08;
    if (n2 & 0x40) b1 |= 0x10;
    if (n0 & 0x40) b1 |= 0x20;
    if (n2 & 0x80) b1 |= 0x40;
    if (n0 & 0x80) b1 |= 0x80;
    if (n1 & 0x01) b2 |= 0x01;
    if (n1 & 0x02) b2 |= 0x02;
    if (n1 & 0x08) b2 |= 0x04;
    if (n1 & 0x04) b2 |= 0x08;
    if (n1 & 0x10) b2 |= 0x10;
    if (n1 & 0x20) b2 |= 0x20;
    bool down = (n2 & 0x01) != 0, up = (n2 & 0x02) != 0;
    bool right = (n2 & 0x04) != 0, left = (n2 & 0x08) != 0;
    if (up && right) hat = 1;
    else if (right && down) hat = 3;
    else if (down && left) hat = 5;
    else if (left && up) hat = 7;
    else if (up) hat = 0;
    else if (right) hat = 2;
    else if (down) hat = 4;
    else if (left) hat = 6;
    uint16_t lx = (uint16_t)(body[5] | ((body[6] & 0x0f) << 8));
    uint16_t ly = (uint16_t)((body[6] >> 4) | (body[7] << 4));
    uint16_t rx = (uint16_t)(body[8] | ((body[9] & 0x0f) << 8));
    uint16_t ry = (uint16_t)((body[9] >> 4) | (body[10] << 4));
    uint16_t ax = scale_switch_stick(lx, false);
    uint16_t ay = scale_switch_stick(ly, true);
    uint16_t arx = scale_switch_stick(rx, false);
    uint16_t ary = scale_switch_stick(ry, true);
    f[1] = b1;
    f[2] = b2;
    f[3] = (uint8_t)(hat & 0x0f);
    f[4] = (uint8_t)(ax & 0xff);
    f[5] = (uint8_t)(ax >> 8);
    f[6] = (uint8_t)(ay & 0xff);
    f[7] = (uint8_t)(ay >> 8);
    f[8] = (uint8_t)(arx & 0xff);
    f[9] = (uint8_t)(arx >> 8);
    f[10] = (uint8_t)(ary & 0xff);
    f[11] = (uint8_t)(ary >> 8);
}

static void build_switch_full(const uint8_t body[SW_BODY_SIZE], uint8_t timer,
                              bool imu, uint8_t f[SW_FULL_SIZE])
{
    memset(f, 0, SW_FULL_SIZE);
    f[0] = 0x30;
    f[1] = timer;
    f[2] = 0x91;
    memcpy(&f[3], &body[2], 9);
    f[12] = 0xb0;
    if (imu) memcpy(&f[13], &body[12], 36);
}

static uint8_t switch_spi_byte(uint32_t a)
{
    static const uint8_t imu_cal[24] = {
        0x00,0x00, 0x00,0x00, 0x00,0x00,
        0x00,0x40, 0x00,0x40, 0x00,0x40,
        0x00,0x00, 0x00,0x00, 0x00,0x00,
        0x3b,0x34, 0x3b,0x34, 0x3b,0x34
    };
    static const uint8_t stick_cal[18] = {
        0x00,0x06,0x60, 0x00,0x08,0x80, 0x00,0x06,0x60,
        0x00,0x08,0x80, 0x00,0x06,0x60, 0x00,0x06,0x60
    };
    static const uint8_t colors[12] = {
        0x32,0x32,0x32, 0xff,0xff,0xff, 0xff,0xff,0xff, 0xff,0xff,0xff
    };
    static const uint8_t six_axis[6] = { 0x50,0xfd,0x00,0x00,0xc6,0x0f };
    static const uint8_t stick_params[18] = {
        0x0f,0x30,0x61, 0x00,0x30,0xf3, 0xd4,0x14,0x54,
        0x41,0x15,0x54, 0xc7,0x79,0x9c, 0x33,0x36,0x63
    };
    static const uint8_t serial[16] = {
        0x00, 0x58,0x41,0x57,0x31,0x30,0x30,0x30,
        0x30,0x30,0x30,0x30,0x30,0x30,0x00
    };
    if (a >= 0x6000 && a < 0x6000 + 16) return serial[a - 0x6000];
    if (a == 0x6012) return 0x03; /* Pro Controller */
    if (a >= 0x6020 && a < 0x6020 + 24) return imu_cal[a - 0x6020];
    if (a >= 0x603d && a < 0x603d + 18) return stick_cal[a - 0x603d];
    if (a >= 0x6050 && a < 0x6050 + 12) return colors[a - 0x6050];
    if (a >= 0x6080 && a < 0x6080 + 6) return six_axis[a - 0x6080];
    if (a >= 0x6086 && a < 0x6086 + 18) return stick_params[a - 0x6086];
    if (a >= 0x6098 && a < 0x6098 + 18) return stick_params[a - 0x6098];
    return 0xff;
}

static void switch_enqueue_reply(struct t2k_usbip_dev *dev,
                                 const uint8_t *frame, uint8_t len)
{
    pthread_mutex_lock(&dev->tx_lock);
    int next = (dev->sw_head + 1) % MAX_REPLIES;
    if (next != dev->sw_tail) {
        memcpy(dev->sw_replies[dev->sw_head].data, frame, len);
        dev->sw_replies[dev->sw_head].len = len;
        dev->sw_head = next;
    } else {
        /* Queue full: replace the newest slot so the latest reply wins. */
        int prev = (dev->sw_head + MAX_REPLIES - 1) % MAX_REPLIES;
        memcpy(dev->sw_replies[prev].data, frame, len);
        dev->sw_replies[prev].len = len;
    }
    pthread_mutex_unlock(&dev->tx_lock);
}

static void switch_handle_proprietary(struct t2k_usbip_dev *dev,
                                      const uint8_t *payload, size_t len)
{
    uint8_t cmd = len > 0 ? payload[0] : 0;
    if (cmd != 0x01 && cmd != 0x02 && cmd != 0x03) return;
    uint8_t r[SW_FULL_SIZE];
    memset(r, 0, sizeof(r));
    r[0] = 0x81;
    r[1] = cmd;
    if (cmd == 0x01) {
        static const uint8_t mac[6] = { 0x98, 0xb6, 0xe9, 0x48, 0x4d, 0x30 };
        r[2] = 0x00;
        r[3] = 0x03;
        for (int i = 0; i < 6; i++) r[4 + i] = mac[5 - i];
    }
    switch_enqueue_reply(dev, r, SW_FULL_SIZE);
}

static void switch_handle_subcommand(struct t2k_usbip_dev *dev,
                                     const uint8_t *payload, size_t len)
{
    if (len < 10) return;
    uint8_t subcmd = payload[9];
    const uint8_t *args = payload + 10;
    size_t args_len = len - 10;
    uint8_t body[SW_BODY_SIZE];
    build_switch_body(dev, body);
    uint8_t r[SW_FULL_SIZE];
    memset(r, 0, sizeof(r));
    r[0] = 0x21;
    r[1] = (uint8_t)(++dev->sw_timer);
    r[2] = 0x91;
    memcpy(&r[3], &body[2], 9);
    r[12] = 0xb0;
    if (dev->sw_imu) memcpy(&r[13], &body[12], 36);
    r[13] = 0x80;
    r[14] = subcmd;
    switch (subcmd) {
    case 0x02: {
        static const uint8_t mac[6] = { 0x98, 0xb6, 0xe9, 0x48, 0x4d, 0x30 };
        r[13] = 0x82;
        r[15] = 0x03;
        r[16] = 0x8b;
        r[17] = 0x03;
        r[18] = 0x02;
        for (int i = 0; i < 6; i++) r[19 + i] = mac[i];
        r[25] = 0x01;
        r[26] = 0x01;
        break;
    }
    case 0x03:
        if (args_len >= 1 && (args[0] == 0x30 || args[0] == 0x31 || args[0] == 0x3f))
            dev->sw_mode = args[0];
        break;
    case 0x04:
        r[13] = 0x83;
        break;
    case 0x10:
        if (args_len >= 5) {
            uint32_t addr = (uint32_t)args[0] | ((uint32_t)args[1] << 8) |
                            ((uint32_t)args[2] << 16) | ((uint32_t)args[3] << 24);
            int n = args[4];
            if (n > 0x1d) n = 0x1d;
            r[13] = 0x90;
            memcpy(&r[15], args, 5);
            for (int i = 0; i < n; i++) r[20 + i] = switch_spi_byte(addr + (uint32_t)i);
        }
        break;
    case 0x21:
        r[13] = 0xa0;
        r[15] = 0x01; r[16] = 0x00; r[17] = 0xff;
        r[18] = 0x00; r[19] = 0x08; r[20] = 0x00;
        r[21] = 0x1b; r[22] = 0x01;
        r[48] = 0xc8;
        break;
    case 0x40:
        if (args_len >= 1) dev->sw_imu = args[0] != 0;
        break;
    case 0x48:
        r[13] = 0x82;
        break;
    default:
        break;
    }
    switch_enqueue_reply(dev, r, SW_FULL_SIZE);
}

static void emit_rumble(struct t2k_usbip_dev *dev, uint8_t left, uint8_t right);

/* Coarse amplitude from one 4-byte Switch HD-rumble block: take the louder
 * of the high-band amplitude (byte 1 bits 1..7, 0..0xC8) and low-band
 * amplitude (9-bit value split across byte 2 bit7 and byte 3, 0x0040..0x8072). */
static uint8_t switch_rumble_amplitude(const uint8_t block[4])
{
    int hf = block[1] & 0xfe;
    int hf_norm = hf * 255 / 0xc8;
    if (hf_norm > 255) hf_norm = 255;
    int msb = (block[2] & 0x80) ? 1 : 0;
    int lo = block[3];
    int lf_norm = 0;
    if (lo >= 0x40 && lo <= 0x72) {
        int index = (lo - 0x40) * 2 + msb;
        lf_norm = index * 255 / 101;
        if (lf_norm > 255) lf_norm = 255;
    }
    return (uint8_t)(hf_norm > lf_norm ? hf_norm : lf_norm);
}

static void switch_handle_output(struct t2k_usbip_dev *dev, uint8_t rid,
                                 const uint8_t *payload, size_t len)
{
    if (rid == 0x80) {
        switch_handle_proprietary(dev, payload, len);
    } else if (rid == 0x01) {
        if (len >= 9) {
            uint8_t left = switch_rumble_amplitude(payload + 1);
            uint8_t right = switch_rumble_amplitude(payload + 5);
            emit_rumble(dev, left, right);
        }
        switch_handle_subcommand(dev, payload, len);
    } else if (rid == 0x10) {
        if (len >= 9) {
            uint8_t left = switch_rumble_amplitude(payload + 1);
            uint8_t right = switch_rumble_amplitude(payload + 5);
            emit_rumble(dev, left, right);
        }
    }
}

static void emit_rumble(struct t2k_usbip_dev *dev, uint8_t left, uint8_t right)
{
    if (!dev->have_last_rumble && left == 0 && right == 0) {
        dev->have_last_rumble = true;
        dev->last_left = dev->last_right = 0;
        return;
    }
    if (!dev->have_last_rumble || dev->last_left != left || dev->last_right != right) {
        dev->have_last_rumble = true;
        dev->last_left = left;
        dev->last_right = right;
        if (dev->rumble_cb) dev->rumble_cb(dev->rumble_ud, left, right);
    }
}

static void parse_sony_output(struct t2k_usbip_dev *dev, uint8_t report_id,
                              const uint8_t *data, size_t len)
{
    uint8_t full[96];
    if (len == 0) return;
    if (data[0] == report_id) {
        if (len > sizeof(full)) len = sizeof(full);
        memcpy(full, data, len);
    } else {
        if (len + 1 > sizeof(full)) len = sizeof(full) - 1;
        full[0] = report_id;
        memcpy(&full[1], data, len);
        len += 1;
    }
    if (dev->profile == PROF_PS4 && report_id == 0x05 && len > 5) {
        uint8_t right = full[4], left = full[5];
        emit_rumble(dev, left, right);
    } else if (dev->profile == PROF_PS5 && report_id == 0x02 && len > 4) {
        uint8_t right = full[3], left = full[4];
        emit_rumble(dev, left, right);
    }
}

static void parse_xbox_output(struct t2k_usbip_dev *dev, const uint8_t *data, size_t len)
{
    if (len < 5) return;
    /* Standard wired Xbox 360 output packet: [0, 8, ?, left, right, ...] or length 8. */
    if (len >= 5 && data[0] == 0x00 && data[1] == 0x08) {
        uint8_t left = data[3], right = data[4];
        emit_rumble(dev, left, right);
    }
}

static void control_data(const uint8_t *setup, const uint8_t *data, size_t data_length)
{
    struct t2k_usbip_dev *dev = g_dev;
    if (!dev) return;
    uint8_t bm = setup[0];
    uint8_t bRequest = setup[1];
    uint16_t wValue = (uint16_t)(setup[2] | (setup[3] << 8));
    uint16_t wLength = (uint16_t)(setup[6] | (setup[7] << 8));
    uint8_t type = (bm >> 5) & 3;
    uint8_t recipient = bm & 0x1f;
    bool in = (bm & 0x80) != 0;

    if (type == 0 && bRequest == 0x09 && recipient == 0) {
        pthread_mutex_lock(&dev->state_lock);
        dev->configured = setup[2] != 0;
        pthread_mutex_unlock(&dev->state_lock);
        return;
    }
    if (type == 2 && recipient == 1 && dev->has_xbox_vendor) {
        if (bm == 0xc1 && bRequest == 0x01 && wValue == 0x0100 && setup[4] == 0 && setup[5] == 0) {
            size_t n = dev->vendor_len < wLength ? dev->vendor_len : wLength;
            usbip_device_transmit(0, dev->vendor_response, n);
            return;
        }
        return;
    }
    if (((type == 1) || (type == 0 && bRequest == 0x06)) &&
        recipient == 1 && dev->has_hid) {
        if (in && bRequest == 0x06) {
            uint8_t desc_type = (uint8_t)(wValue >> 8);
            if (desc_type == 0x22) {
                size_t n = dev->report_desc_len < wLength ? dev->report_desc_len : wLength;
                usbip_device_transmit(0, dev->report_desc, n);
            } else if (desc_type == 0x21) {
                size_t n = dev->hid_class_len < wLength ? dev->hid_class_len : wLength;
                usbip_device_transmit(0, dev->hid_class_desc, n);
            }
            return;
        }
        if (in && bRequest == 0x01) {
            uint8_t rtype = (uint8_t)(wValue >> 8);
            uint8_t rid = (uint8_t)(wValue & 0xff);
            if (rtype == 0x01) {
                uint8_t report[SW_FULL_SIZE];
                size_t rlen = 0;
                if (dev->profile == PROF_XBOX) {
                    build_xbox_report(dev, report, &rlen);
                } else if (dev->profile == PROF_SWITCH) {
                    uint8_t body[SW_BODY_SIZE];
                    build_switch_body(dev, body);
                    if (dev->sw_mode == 0x30 || dev->sw_mode == 0x31) {
                        build_switch_full(body, (uint8_t)dev->sw_timer, dev->sw_imu, report);
                        rlen = SW_FULL_SIZE;
                    } else {
                        build_switch_simple(body, report);
                        rlen = SW_SIMPLE_SIZE;
                    }
                } else {
                    build_ps_report(dev, report);
                    rlen = SW_FULL_SIZE;
                }
                size_t n = rlen < wLength ? rlen : wLength;
                usbip_device_transmit(0, report, n);
                return;
            }
            if (rtype == 0x03) {
                if (dev->profile == PROF_SWITCH) {
                    uint8_t report[SW_FULL_SIZE];
                    memset(report, 0, sizeof(report));
                    size_t n = wLength < sizeof(report) ? wLength : sizeof(report);
                    usbip_device_transmit(0, report, n);
                    return;
                }
                uint8_t reply[256];
                memset(reply, 0, sizeof(reply));
                int n = -1;
                if (dev->profile == PROF_PS4 || dev->profile == PROF_PS5) {
                    bool ds4 = dev->profile == PROF_PS4;
                    switch (rid) {
                    case 0x05:
                        if (wLength >= 41) {
                            reply[0] = rid;
                            memcpy(&reply[1], ds4 ? SonyCalibrationDs4Bt : SonyCalibration, 34);
                            n = 41;
                        }
                        break;
                    case 0x02:
                        if (wLength >= 37) {
                            size_t len = wLength >= 41 ? 41 : 37;
                            reply[0] = rid;
                            memcpy(&reply[1], SonyCalibration, len - 1);
                            n = (int)len;
                        }
                        break;
                    case 0x09:
                        if (wLength >= 20) {
                            reply[0] = rid;
                            reply[1] = 0x02; reply[2] = 0x48; reply[3] = 0x4d;
                            reply[6] = 0x00;
                            n = 20;
                        }
                        break;
                    case 0x12:
                        if (wLength >= 16) {
                            reply[0] = rid;
                            reply[1] = 0x02; reply[2] = 0x48; reply[3] = 0x4d;
                            reply[6] = 0x00;
                            n = 16;
                        }
                        break;
                    case 0x20:
                        if (wLength >= 64) {
                            if (ds4) {
                                memcpy(reply, Ds4FeatureReport20, sizeof(Ds4FeatureReport20));
                                n = (int)sizeof(Ds4FeatureReport20);
                            } else {
                                memcpy(reply, Ds5FirmwareInfo, sizeof(Ds5FirmwareInfo));
                                n = (int)sizeof(Ds5FirmwareInfo);
                            }
                        }
                        break;
                    case 0x81:
                        if (wLength >= 64) {
                            memcpy(reply, Ds4FeatureReport81, sizeof(Ds4FeatureReport81));
                            n = (int)sizeof(Ds4FeatureReport81);
                        }
                        break;
                    case 0x22:
                        if (wLength >= 64) {
                            reply[0] = rid;
                            n = 64;
                        }
                        break;
                    case 0xa3:
                        if (wLength >= 49) {
                            memcpy(reply, Ds4FirmwareInfo, sizeof(Ds4FirmwareInfo));
                            n = (int)sizeof(Ds4FirmwareInfo);
                        }
                        break;
                    default:
                        break;
                    }
                }
                if (n > 0) {
                    size_t send = (size_t)n < wLength ? (size_t)n : wLength;
                    usbip_device_transmit(0, reply, send);
                }
                return;
            }
            return;
        }
        if (!in && bRequest == 0x09) {
            uint8_t rtype = (uint8_t)(wValue >> 8);
            uint8_t rid = (uint8_t)(wValue & 0xff);
            if (dev->profile == PROF_SWITCH && rtype != 0x03) {
                uint8_t srid = rid;
                const uint8_t *sdata = data;
                size_t slen = data_length;
                if (srid != 0x80 && srid != 0x01 && srid != 0x10) {
                    if (slen > 0 && (data[0] == 0x80 || data[0] == 0x01 || data[0] == 0x10)) {
                        srid = data[0];
                        sdata = data + 1;
                        slen--;
                    }
                } else if (slen > 0 && data[0] == srid && slen != 63) {
                    sdata = data + 1;
                    slen--;
                }
                if (srid == 0x80 || srid == 0x01 || srid == 0x10)
                    switch_handle_output(dev, srid, sdata, slen);
                return;
            }
            if (rtype == 0x02 && (dev->profile == PROF_PS4 || dev->profile == PROF_PS5)) {
                parse_sony_output(dev, rid, data, data_length);
            } else if (dev->profile == PROF_XBOX && rtype == 0x02) {
                parse_xbox_output(dev, data, data_length);
            } else if (rtype == 0x03 && dev->profile == PROF_SWITCH) {
                if (rid == 0x80 || rid == 0x01 || rid == 0x10)
                    switch_handle_output(dev, rid, data, data_length);
            }
            return;
        }
        if (in && bRequest == 0x02) {
            uint8_t v = 0;
            usbip_device_transmit(0, &v, 1);
            return;
        }
        if (in && bRequest == 0x03) {
            uint8_t v = 1;
            usbip_device_transmit(0, &v, 1);
            return;
        }
        return;
    }
}

static void endpoint_out(uint8_t ep, const uint8_t *data, size_t len)
{
    struct t2k_usbip_dev *dev = g_dev;
    if (!dev) return;
    if (dev->profile == PROF_SWITCH && ep == dev->output_ep) {
        if (len > 0) {
            uint8_t rid = data[0];
            if (rid == 0x80 || rid == 0x01 || rid == 0x10)
                switch_handle_output(dev, rid, data + 1, len - 1);
        }
        return;
    }
    if ((dev->profile == PROF_PS4 || dev->profile == PROF_PS5) && ep == dev->output_ep) {
        if (len > 0) parse_sony_output(dev, data[0], data, len);
        return;
    }
    if (dev->profile == PROF_XBOX && ep == dev->output_ep) {
        parse_xbox_output(dev, data, len);
    }
}

static void reset_device(void)
{
    struct t2k_usbip_dev *dev = g_dev;
    if (!dev) return;
    pthread_mutex_lock(&dev->state_lock);
    dev->configured = false;
    dev->ps_seq = 0;
    pthread_mutex_unlock(&dev->state_lock);
    pthread_mutex_lock(&dev->tx_lock);
    dev->sw_head = dev->sw_tail = 0;
    dev->sw_reply_wait = false;
    dev->sw_mode = 0x3f;
    dev->sw_timer = 0;
    dev->sw_imu = false;
    pthread_mutex_unlock(&dev->tx_lock);
}

static const char *profile_to_str(enum profile_type p)
{
    switch (p) {
    case PROF_XBOX: return "xbox";
    case PROF_PS4: return "ps4";
    case PROF_PS5: return "ps5";
    case PROF_SWITCH: return "switch";
    }
    return "unknown";
}

const char *t2k_usbip_profile_canonical(const char *name)
{
    if (!name) return NULL;
    if (strcmp(name, "xbox") == 0 || strcmp(name, "xbox360") == 0 ||
        strcmp(name, "xbox-360") == 0) return "xbox";
    if (strcmp(name, "ps4") == 0 || strcmp(name, "dualshock") == 0 ||
        strcmp(name, "dualshock-4-v2") == 0) return "ps4";
    if (strcmp(name, "ps5") == 0 || strcmp(name, "dualsense") == 0) return "ps5";
    if (strcmp(name, "switch") == 0 || strcmp(name, "switch-pro") == 0) return "switch";
    return NULL;
}

uint16_t t2k_usbip_profile_vid(const char *profile)
{
    const char *p = t2k_usbip_profile_canonical(profile);
    if (!p) return 0;
    if (strcmp(p, "xbox") == 0) return 0x045e;
    if (strcmp(p, "ps4") == 0 || strcmp(p, "ps5") == 0) return 0x054c;
    return 0x057e;
}

uint16_t t2k_usbip_profile_pid(const char *profile)
{
    const char *p = t2k_usbip_profile_canonical(profile);
    if (!p) return 0;
    if (strcmp(p, "xbox") == 0) return 0x028e;
    if (strcmp(p, "ps4") == 0) return 0x09cc;
    if (strcmp(p, "ps5") == 0) return 0x0ce6;
    return 0x2009;
}

struct t2k_usbip_dev *t2k_usbip_dev_create(const char *profile,
                                           const char *busid,
                                           uint32_t busnum, uint32_t devnum,
                                           char *err, size_t errlen)
{
    const char *p = t2k_usbip_profile_canonical(profile);
    if (!p) {
        if (err) snprintf(err, errlen, "unknown USBIP profile '%s'", profile ? profile : "");
        return NULL;
    }
    struct t2k_usbip_dev *dev = calloc(1, sizeof(*dev));
    if (!dev) {
        if (err) snprintf(err, errlen, "out of memory");
        return NULL;
    }
    memset(&dev->state, 0, sizeof(dev->state));
    dev->state.hat = T2K_USBIP_HAT_NONE;
    pthread_mutex_init(&dev->state_lock, NULL);
    pthread_mutex_init(&dev->tx_lock, NULL);
    dev->sw_mode = 0x3f;
    snprintf(dev->busid, sizeof(dev->busid), "%s", busid && *busid ? busid : "1-1");
    dev->udev.device_desc = dev->device_desc;
    dev->udev.config_desc = dev->config_desc;
    dev->udev.langid_desc = dev->langid_desc;
    dev->udev.usb_strings = dev->strings;
    dev->udev.control_data_callback = control_data;
    dev->udev.ep_data_callback = endpoint_out;
    dev->udev.reset_callback = reset_device;
    dev->udev.speed = USB_SPEED_FULL;
    dev->udev.busid = dev->busid;
    dev->udev.busnum = busnum;
    dev->udev.devnum = devnum;

    const char *devhex = NULL, *cfghex = NULL, *repthex = NULL, *hidhex = NULL;
    const char *mfr = NULL, *prod = NULL, *serial = NULL;
    if (strcmp(p, "xbox") == 0) {
        dev->profile = PROF_XBOX;
        devhex = XBOX_DEV; cfghex = XBOX_CFG;
        mfr = "Microsoft"; prod = "Xbox 360 Controller for Windows"; serial = "000000000001";
        dev->has_xbox_vendor = true;
        dev->input_ep = 1; dev->output_ep = 1;
        dev->vendor_len = hex_decode(XBOX_VENDOR, dev->vendor_response, sizeof(dev->vendor_response));
    } else if (strcmp(p, "ps4") == 0) {
        dev->profile = PROF_PS4;
        devhex = PS4_DEV; cfghex = PS4_CFG; repthex = PS4_REPORT;
        hidhex = "09211101000122fb01";
        mfr = "Sony Interactive Entertainment"; prod = "Wireless Controller"; serial = "JDM-050";
        dev->has_hid = true; dev->has_sony = true;
        dev->input_ep = 4; dev->output_ep = 3;
    } else if (strcmp(p, "ps5") == 0) {
        dev->profile = PROF_PS5;
        devhex = PS5_DEV; cfghex = PS5_CFG; repthex = PS5_REPORT;
        hidhex = "092111010001221101";
        mfr = "Sony Interactive Entertainment"; prod = "DualSense Wireless Controller"; serial = "000000000001";
        dev->has_hid = true; dev->has_sony = true;
        dev->input_ep = 4; dev->output_ep = 3;
    } else {
        dev->profile = PROF_SWITCH;
        devhex = SWITCH_DEV; cfghex = SWITCH_CFG; repthex = SWITCH_REPORT;
        hidhex = "092111010001229500";
        mfr = "Nintendo Co., Ltd."; prod = "Pro Controller"; serial = "000000000001";
        dev->has_hid = true; dev->has_switch = true;
        dev->input_ep = 1; dev->output_ep = 1;
    }
    dev->device_desc_len = hex_decode(devhex, dev->device_desc, sizeof(dev->device_desc));
    dev->config_desc_len = hex_decode(cfghex, dev->config_desc, sizeof(dev->config_desc));
    if (repthex) dev->report_desc_len = hex_decode(repthex, dev->report_desc, sizeof(dev->report_desc));
    if (hidhex) dev->hid_class_len = hex_decode(hidhex, dev->hid_class_desc, sizeof(dev->hid_class_desc));
    dev->langid_desc[0] = 4; dev->langid_desc[1] = 3;
    dev->langid_desc[2] = 0x09; dev->langid_desc[3] = 0x04;
    dev->strings[0].id = 1; dev->strings[0].string = mfr;
    dev->strings[1].id = 2; dev->strings[1].string = prod;
    dev->strings[2].id = 3; dev->strings[2].string = serial;
    dev->strings[3].id = 0; dev->strings[3].string = NULL;
    g_dev = dev;
    (void)profile_to_str;
    return dev;
}

void t2k_usbip_dev_destroy(struct t2k_usbip_dev *dev)
{
    if (!dev) return;
    if (g_dev == dev) g_dev = NULL;
    pthread_mutex_destroy(&dev->state_lock);
    pthread_mutex_destroy(&dev->tx_lock);
    free(dev);
}

const usbip_device_t *t2k_usbip_dev_device(const struct t2k_usbip_dev *dev)
{
    return dev ? &dev->udev : NULL;
}

void t2k_usbip_dev_update_state(struct t2k_usbip_dev *dev,
                                const struct t2k_usbip_state *state)
{
    if (!dev || !state) return;
    pthread_mutex_lock(&dev->state_lock);
    dev->state = *state;
    if (dev->state.hat > 8) dev->state.hat = 8;
    pthread_mutex_unlock(&dev->state_lock);
}

void t2k_usbip_dev_set_rumble_cb(struct t2k_usbip_dev *dev,
                                 t2k_usbip_rumble_cb cb, void *ud)
{
    if (!dev) return;
    dev->rumble_cb = cb;
    dev->rumble_ud = ud;
}

bool t2k_usbip_dev_configured(struct t2k_usbip_dev *dev)
{
    if (!dev) return false;
    pthread_mutex_lock(&dev->state_lock);
    bool v = dev->configured;
    pthread_mutex_unlock(&dev->state_lock);
    return v;
}

void t2k_usbip_dev_tick(struct t2k_usbip_dev *dev)
{
    if (!dev || !t2k_usbip_dev_configured(dev)) return;

    if (dev->profile == PROF_SWITCH) {
        pthread_mutex_lock(&dev->tx_lock);
        if (dev->sw_reply_wait) {
            if (usbip_device_endpoint_pending(dev->input_ep)) {
                pthread_mutex_unlock(&dev->tx_lock);
                return;
            }
            dev->sw_reply_wait = false;
        }
        if (dev->sw_head != dev->sw_tail) {
            struct sw_frame *fr = &dev->sw_replies[dev->sw_tail];
            usbip_device_transmit_replace(dev->input_ep, fr->data, fr->len);
            dev->sw_tail = (dev->sw_tail + 1) % MAX_REPLIES;
            dev->sw_reply_wait = true;
            pthread_mutex_unlock(&dev->tx_lock);
            return;
        }
        uint8_t body[SW_BODY_SIZE];
        build_switch_body(dev, body);
        uint8_t frame[SW_FULL_SIZE];
        size_t len;
        if (dev->sw_mode == 0x30 || dev->sw_mode == 0x31) {
            build_switch_full(body, (uint8_t)(dev->sw_timer++), dev->sw_imu, frame);
            len = SW_FULL_SIZE;
        } else {
            build_switch_simple(body, frame);
            len = SW_SIMPLE_SIZE;
        }
        usbip_device_transmit_replace(dev->input_ep, frame, len);
        pthread_mutex_unlock(&dev->tx_lock);
        return;
    }

    if (dev->profile == PROF_XBOX) {
        uint8_t report[SW_FULL_SIZE];
        size_t len = 0;
        build_xbox_report(dev, report, &len);
        usbip_device_transmit_replace(dev->input_ep, report, len);
        return;
    }

    uint8_t report[SW_FULL_SIZE];
    build_ps_report(dev, report);
    if (dev->profile == PROF_PS4 || dev->profile == PROF_PS5)
        usbip_device_transmit_replace(dev->input_ep, report, SW_FULL_SIZE);
}
