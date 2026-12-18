/* touch2key CLI entry point.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#define _GNU_SOURCE
#include "config.h"
#include "probe.h"
#include "session.h"
#include "util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void usage(FILE *out)
{
    fprintf(out,
        "touch2key - Linux Wayland touch layout input system\n"
        "usage:\n"
        "  touch2key probe [--test-touchscreen DEV]\n"
        "  touch2key validate --config FILE\n"
        "  touch2key run --config FILE [--game \"CMD\"]\n"
        "                 [--backend auto|native_layer_shell|nested_gamescope|nested_labwc]\n"
        "                 [--resolution WxH] [--touch-mode touchpad|touchscreen]\n"
        "                 [--compositor-cursor]\n"
        "  touch2key --version\n"
        "\n"
        "The layout is a versioned JSON file (v1) with orientation-specific layers and controls.\n"
        "Only one Xbox-type uinput gamepad is supported by this build.\n");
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
    if (strcmp(cmd, "validate") == 0) {
        const char *cfg = NULL;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) cfg = argv[++i];
            else { T2K_ERR("validate: unknown argument '%s'", argv[i]); return 2; }
        }
        if (!cfg) { T2K_ERR("validate: --config is required"); return 2; }
        return t2k_cmd_validate(cfg);
    }
    if (strcmp(cmd, "run") == 0) {
        struct t2k_run_opts opts;
        memset(&opts, 0, sizeof(opts));
        opts.backend = T2K_BACKEND_AUTO;
        opts.touch_mode = -1;
        const char *res = NULL;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
                opts.config_path = argv[++i];
            } else if (strcmp(argv[i], "--game") == 0 && i + 1 < argc) {
                opts.game_cmd = argv[++i];
            } else if (strcmp(argv[i], "--backend") == 0 && i + 1 < argc) {
                if (t2k_parse_backend(argv[++i], &opts.backend) < 0) {
                    T2K_ERR("run: unknown backend (use auto|native_layer_shell|nested_gamescope|nested_labwc)");
                    return 2;
                }
            } else if (strcmp(argv[i], "--resolution") == 0 && i + 1 < argc) {
                res = argv[++i];
            } else if (strcmp(argv[i], "--inside") == 0) {
                opts.inside = true;
            } else if (strcmp(argv[i], "--compositor-cursor") == 0) {
                opts.use_compositor_cursor = true;
            } else if (strcmp(argv[i], "--touch-mode") == 0 && i + 1 < argc) {
                const char *tm = argv[++i];
                if (strcmp(tm, "touchpad") == 0) opts.touch_mode = T2K_TOUCHPAD;
                else if (strcmp(tm, "touchscreen") == 0) opts.touch_mode = T2K_TOUCHSCREEN;
                else { T2K_ERR("run: --touch-mode must be touchpad or touchscreen"); return 2; }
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
        if (!opts.config_path) {
            const char *envcfg = getenv("TOUCH2KEY_CONFIG");
            if (envcfg && *envcfg) opts.config_path = envcfg;
            else if (access("layouts/default.json", R_OK) == 0) opts.config_path = "layouts/default.json";
            else { T2K_ERR("run: --config is required (or set TOUCH2KEY_CONFIG)"); return 2; }
        }
        return t2k_session_run(&opts);
    }
    T2K_ERR("unknown command '%s'", cmd);
    usage(stderr);
    return 2;
}
