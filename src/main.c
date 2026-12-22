/* touch2key CLI entry point.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#define _GNU_SOURCE
#include "config.h"
#include "editor.h"
#include "t2k-config.h"
#include "probe.h"
#include "session.h"
#include "util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef T2K_ENABLE_NESTED_LABWC
#define T2K_NESTED_LABWC_OPT "|nested_labwc"
#else
#define T2K_NESTED_LABWC_OPT ""
#endif
#define T2K_NESTED_BACKEND_OPT T2K_NESTED_LABWC_OPT
#ifndef T2K_DEFAULT_CONFIG_PATH
#define T2K_DEFAULT_CONFIG_PATH "/usr/local/share/touch2key/layouts/default.json"
#endif

static void usage(FILE *out)
{
    fprintf(out,
        "touch2key - Linux Wayland touch layout input system\n"
        "usage:\n"
        "  touch2key probe [--test-touchscreen DEV]\n"
        "  touch2key validate\n"
        "  touch2key edit [LAYOUT.json]\n"
        "  touch2key run [--launch \"CMD\"]\n"
        "                 [--backend auto|native_layer_shell|sway" T2K_NESTED_BACKEND_OPT "]\n"
        "                 [--resolution WxH]\n"
        "                 [--compositor-cursor] [--wayland-pointer]\n"
        "  touch2key --version\n"
        "\n"
        "The layout is a versioned JSON file (v1) with orientation-specific layers and controls.\n"
        "Gamepads may be Xbox 360 uinput (default), Xbox 360 USBIP, or input-only DualShock/DualSense/Switch Pro USBIP.\n");
}

static const char *resolve_default_config(void)
{
    const char *envcfg = getenv("TOUCH2KEY_CONFIG");
    if (envcfg && *envcfg) return envcfg;
    const char *user = t2k_user_layout(false);
    if (user && access(user, R_OK) == 0) return user;
    user = t2k_template_target("default.json", false);
    if (user && access(user, R_OK) == 0) return user;
    if (access("layouts/default.json", R_OK) == 0) return "layouts/default.json";
    if (access(T2K_DEFAULT_CONFIG_PATH, R_OK) == 0) return T2K_DEFAULT_CONFIG_PATH;
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        usage(stderr);
        return 2;
    }
    const char *cmd = argv[1];
    if (strcmp(cmd, "--version") == 0 || strcmp(cmd, "-V") == 0) {
        printf("touch2key\n");
        return 0;
    }
    if (strcmp(cmd, "--help") == 0 || strcmp(cmd, "-h") == 0 || strcmp(cmd, "help") == 0) {
        usage(stdout);
        return 0;
    }
    if (strcmp(cmd, "probe") == 0) {
        const char *ts = NULL;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--test-touchscreen") == 0 && i + 1 < argc) ts = argv[++i];
            else { T2K_ERR("probe: unknown argument '%s'", argv[i]); return 2; }
        }
        return t2k_cmd_probe(ts);
    }
    if (!strcmp(cmd, "edit")) {
        if (argc > 3) { usage(stderr); return 2; }
        const char *path = argc == 3 ? argv[2] : resolve_default_config();
        if (!path) { T2K_ERR("no layout found"); return 2; }
        const char *target = t2k_edit_target(path);
        if (target && target != path && access(target, R_OK) == 0) path = target;
        return t2k_editor_exec(path, target, false, false);
    }
    if (strcmp(cmd, "validate") == 0) {
        if (argc > 2) {
            T2K_ERR("validate: unknown argument '%s'", argv[2]);
            return 2;
        }
        const char *cfg = resolve_default_config();
        if (!cfg) {
            T2K_ERR("validate: no layout found (set TOUCH2KEY_CONFIG or install default layout)");
            return 2;
        }
        return t2k_cmd_validate(cfg);
    }
    if (strcmp(cmd, "run") == 0) {
        struct t2k_run_opts opts;
        memset(&opts, 0, sizeof(opts));
        opts.backend = T2K_BACKEND_AUTO;
        opts.touch_mode = -1;
        const char *res = NULL;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--launch") == 0 && i + 1 < argc) {
                opts.launch_cmd = argv[++i];
            } else if (strcmp(argv[i], "--backend") == 0 && i + 1 < argc) {
                if (t2k_parse_backend(argv[++i], &opts.backend) < 0) {
                    T2K_ERR("run: unknown backend (use auto|native_layer_shell|sway" T2K_NESTED_BACKEND_OPT ")");
                    return 2;
                }
            } else if (strcmp(argv[i], "--resolution") == 0 && i + 1 < argc) {
                res = argv[++i];
            } else if (strcmp(argv[i], "--inside") == 0) {
                opts.inside = true;
            } else if (strcmp(argv[i], "--compositor-cursor") == 0) {
                opts.use_compositor_cursor = true;
            } else if (strcmp(argv[i], "--wayland-pointer") == 0) {
                opts.wayland_pointer = true;
            } else if (strcmp(argv[i], "--test-touchscreen") == 0 && i + 1 < argc) {
                opts.test_touchscreen = argv[++i];
            } else {
                T2K_ERR("run: unknown argument '%s'", argv[i]);
                return 2;
            }
        }
        if (res) {
            if (t2k_parse_resolution(res, &opts.width, &opts.height) < 0) {
                T2K_ERR("run: bad --resolution '%s' (expected WxH)", res);
                return 2;
            }
        }
        opts.config_path = resolve_default_config();
        if (!opts.config_path) {
            T2K_ERR("run: no layout found (set TOUCH2KEY_CONFIG or install default layout)");
            return 2;
        }
        return t2k_session_run(&opts);
    }
    T2K_ERR("unknown command '%s'", cmd);
    usage(stderr);
    return 2;
}
