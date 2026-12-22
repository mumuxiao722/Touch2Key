/* Input-only USBIP gamepad profiles for touch2key helper.
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Device descriptors and report layout are based on the input-only
 * personas from the MIT-licensed GKMD fork (https://github.com/4zyz4/GKMD,
 * derived from https://github.com/hifihedgehog/HIDMaestro v1.5.1).
 * See helper/LICENSE.GKMD and README.md ("Third-party projects and licenses").
 */
#ifndef T2K_USBIP_PROFILES_H
#define T2K_USBIP_PROFILES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "usbip_proto.h"
#include "usbip_server_api.h"

struct t2k_usbip_dev;

typedef void (*t2k_usbip_rumble_cb)(void *ud, uint8_t left, uint8_t right);

struct t2k_usbip_dev *t2k_usbip_dev_create(const char *profile,
                                           const char *busid,
                                           uint32_t busnum, uint32_t devnum,
                                           char *err, size_t errlen);
void t2k_usbip_dev_destroy(struct t2k_usbip_dev *dev);
const usbip_device_t *t2k_usbip_dev_device(const struct t2k_usbip_dev *dev);
void t2k_usbip_dev_update_state(struct t2k_usbip_dev *dev,
                                const struct t2k_usbip_state *state);
void t2k_usbip_dev_tick(struct t2k_usbip_dev *dev);
void t2k_usbip_dev_set_rumble_cb(struct t2k_usbip_dev *dev,
                                 t2k_usbip_rumble_cb cb, void *ud);
bool t2k_usbip_dev_configured(struct t2k_usbip_dev *dev);
const char *t2k_usbip_profile_canonical(const char *name);
uint16_t t2k_usbip_profile_vid(const char *profile);
uint16_t t2k_usbip_profile_pid(const char *profile);

#endif
