/* Main-process side of the touch2key USBIP helper.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_USBIP_H
#define T2K_USBIP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include "usbip_proto.h"

struct t2k_usbip_probe_result {
    bool helper_available;
    bool vhci_available;
    bool vhci_loaded;
    bool vhci_module_file;
    bool core_loaded;
    bool core_module_file;
    bool loadable;
    bool privileged;
    bool pkexec_available;
    int free_ports;
    bool available;
    char helper_path[512];
    char sysfs[256];
    char detail[256];
};

struct t2k_usbip_reader {
    uint8_t buf[512];
    size_t len;
};

typedef void (*t2k_usbip_msg_cb)(void *ud, uint32_t type,
                                 const void *payload, uint32_t len);

bool t2k_usbip_find_helper(char *out, size_t outlen);
int t2k_usbip_probe(struct t2k_usbip_probe_result *out);
int t2k_usbip_preauthorize(void);
void t2k_usbip_shutdown(void);
int t2k_usbip_attach(int tcp_port, const char *busid, int *out_vhci,
                     bool *out_loaded_vhci, bool *out_loaded_core,
                     char *err, size_t errlen);
int t2k_usbip_start(const char *profile, const char *busid,
                    uint32_t busnum, uint32_t devnum,
                    pid_t *out_pid, int *out_w, int *out_r,
                    int *out_vhci_port, bool *out_loaded_vhci,
                    bool *out_loaded_core, char *err, size_t errlen);
void t2k_usbip_stop(pid_t *pid, int *ipc_w, int *ipc_r, int *vhci_port);
int t2k_usbip_unload(bool vhci, bool core, char *err, size_t errlen);
int t2k_usbip_send_state(int ipc_w, const struct t2k_usbip_state *state);
int t2k_usbip_read_msgs(struct t2k_usbip_reader *rd, int ipc_r,
                        t2k_usbip_msg_cb cb, void *ud);
int t2k_usbip_detach(int vhci_port, char *err, size_t errlen);

#endif
