/* SPDX-License-Identifier: GPL-3.0-only */
#define _GNU_SOURCE
#include "editor.h"
#include "usbip.h"
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef T2K_EDITOR_DIR
#define T2K_EDITOR_DIR "/usr/local/share/touch2key/editor"
#endif
#ifndef T2K_DEFAULT_CONFIG_PATH
#define T2K_DEFAULT_CONFIG_PATH "/usr/local/share/touch2key/layouts/default.json"
#endif

static const char *user_config_dir(bool create)
{
    static char dir[PATH_MAX];
    char base[PATH_MAX];
    const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    if (xdg && *xdg == '/') {
        if (snprintf(base, sizeof(base), "%s", xdg) >= (int)sizeof(base)) return NULL;
    } else if (!home || snprintf(base, sizeof(base), "%s/.config", home) >= (int)sizeof(base)) {
        return NULL;
    }
    if (snprintf(dir, sizeof(dir), "%s/touch2key", base) >= (int)sizeof(dir)) return NULL;
    if (create) {
        if (mkdir(base, 0700) && errno != EEXIST) return NULL;
        if (mkdir(dir, 0700) && errno != EEXIST) return NULL;
    }
    return dir;
}

/* Stable, separate writable targets for the shipped layouts. */
const char *t2k_template_target(const char *base, bool create)
{
    const char *dir = user_config_dir(create);
    if (!dir) return NULL;
    static char copy[PATH_MAX];
    /* FNV-1a of the basename, independent of install directory or label.
     * Also used by template_copy() in the menu. */
    uint64_t id = UINT64_C(14695981039346656037);
    for (const unsigned char *p = (const unsigned char *)base; *p; ++p)
        id = (id ^ *p) * UINT64_C(1099511628211);
    if (snprintf(copy, sizeof(copy), "%s/%016llx.json", dir,
                 (unsigned long long)id) >= (int)sizeof(copy)) return NULL;
    return copy;
}

const char *t2k_edit_target(const char *layout)
{
    char resolved[PATH_MAX], dir[PATH_MAX];
    const char *templates[] = { T2K_DEFAULT_CONFIG_PATH, "layouts/default.json" };
    if (!realpath(layout, resolved)) return layout;
    const char *base = strrchr(resolved, '/') + 1;
    for (size_t i = 0; i < sizeof(templates) / sizeof(templates[0]); i++) {
        if (!realpath(templates[i], dir)) continue;
        strrchr(dir, '/')[1] = 0;
        if (!strncmp(resolved, dir, strlen(dir)) && resolved + strlen(dir) == base)
            return t2k_template_target(base, true);
    }
    return layout;
}

int t2k_editor_exec(const char *layout, const char *output, bool in_game, bool settings)
{
    char exe[PATH_MAX], script[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe)-1);
    if (n <= 0 || !output) return 1;
    exe[n] = '\0';
    const char *slash = strrchr(exe, '/');
    if (!slash || snprintf(script, sizeof(script), "%.*s/editor/editor.py",
                           (int)(slash - exe), exe) >= (int)sizeof(script)) return 1;
    if (access(script, R_OK) != 0)
        snprintf(script, sizeof(script), "%s/editor.py", T2K_EDITOR_DIR);
    if (access(script, R_OK) != 0) {
        fprintf(stderr, "touch2key: editor missing: %s\n", script);
        return 1;
    }
    /* The unprivileged helper only inspects module availability and ports.
     * It must not load a module or request authentication to open the UI. */
    struct t2k_usbip_probe_result usb = {0};
    const char *reason = "";
    if (t2k_usbip_probe(&usb) != 0) {
        if (!usb.helper_available) reason = "USB/IP 辅助程序缺失或探测失败";
        else if (!usb.vhci_available && !usb.vhci_loaded && !usb.vhci_module_file)
            reason = "当前内核不支持 USB/IP 虚拟手柄，未找到 vhci_hcd 模块";
        else if (usb.vhci_available && usb.free_ports <= 0)
            reason = "没有空闲的 USB/IP 端口";
        else if (!usb.privileged && !usb.pkexec_available)
            reason = "没有挂载虚拟设备的权限，且未找到 pkexec";
        else reason = "无法使用 USB/IP 虚拟主机控制器";
    }
    setenv("T2K_USBIP_DISABLED", reason, 1);
    setenv("T2K_DEFAULT_TEMPLATE", T2K_DEFAULT_CONFIG_PATH, 1);
    if (!in_game) {
        unsetenv("T2K_QUICK_FD");
        unsetenv("T2K_LAUNCHES_GAME");
    }
    setenv("T2K_EDITOR_IN_GAME", in_game ? "1" : "0", 1);
    setenv("T2K_EDITOR_SETTINGS", settings ? "1" : "0", 1);
    setenv("PYTHONDONTWRITEBYTECODE", "1", 1);
    if (in_game) {
        const char *swaysock = getenv("SWAYSOCK");
        const char *nested = getenv("T2K_EDITOR_NESTED");
        const char *xdisplay = getenv("DISPLAY");
        bool sway_native_ui = swaysock && *swaysock &&
            !(nested && *nested) && xdisplay && *xdisplay;
        if (sway_native_ui) {
            /* Native Sway in-game UI runs on XWayland as an override-redirect
             * surface so opening it does not deactivate a fullscreen X11 game
             * (which would make GLFW/XWayland games auto-iconify). */
            setenv("GDK_BACKEND", "x11", 1);
            setenv("T2K_EDITOR_SWAY_X11", "1", 1);
        } else {
            setenv("GDK_BACKEND", "wayland", 1);
            unsetenv("T2K_EDITOR_SWAY_X11");
        }
        setenv("GSK_RENDERER", "cairo", 0);
    } else {
        unsetenv("T2K_EDITOR_SWAY_X11");
    }
    execlp("python3", "python3", script, "--layout", layout, "--touch2key", exe,
           "--output", output, in_game ? "--in-game" : NULL, (char *)NULL);
    perror("touch2key: python3 editor");
    return 1;
}
