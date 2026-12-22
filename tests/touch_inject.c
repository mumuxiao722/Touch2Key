/* Synthetic protocol-B touchscreen for automated integration tests.
 * Optional argv[1] selects the device name (default below).
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Creates a uinput touchscreen and reads line commands on stdin:
 *   down <slot> <nx> <ny>
 *   move <slot> <nx> <ny>
 *   up <slot>
 *   nap <ms>
 *   quit
 * Coordinates nx,ny are normalized 0..1 of the raw touchscreen range.
 * Prints "INJECT_NODE /dev/input/eventN" after device creation.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define MAXX 30479
#define MAXY 20319

static int ufd = -1;

static void emit(int type, int code, int val)
{
    struct input_event ie;
    memset(&ie, 0, sizeof(ie));
    ie.type = (uint16_t)type;
    ie.code = (uint16_t)code;
    ie.value = val;
    if (write(ufd, &ie, sizeof(ie)) != (ssize_t)sizeof(ie)) perror("write");
}

static void abs_setup(int code, int min, int max)
{
    if (ioctl(ufd, UI_SET_ABSBIT, code) < 0) perror("UI_SET_ABSBIT");
    struct uinput_abs_setup as;
    memset(&as, 0, sizeof(as));
    as.code = (uint16_t)code;
    as.absinfo.minimum = min;
    as.absinfo.maximum = max;
    if (ioctl(ufd, UI_ABS_SETUP, &as) < 0) perror("UI_ABS_SETUP");
}

static const char *g_dev_name = "touch2key Test Touchscreen";

static int find_node(char *out, size_t outlen)
{
    for (int i = 0; i < 128; i++) {
        char path[160];
        snprintf(path, sizeof(path), "/sys/class/input/event%d/device/name", i);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char buf[256] = "";
        if (!fgets(buf, sizeof(buf), f)) { fclose(f); continue; }
        fclose(f);
        buf[strcspn(buf, "\r\n")] = '\0';
        if (strcmp(buf, g_dev_name) == 0) {
            snprintf(out, outlen, "/dev/input/event%d", i);
            return i;
        }
    }
    return -1;
}

int main(int argc, char **argv)
{
    const char *dev_name = (argc > 1 && argv[1] && *argv[1])
        ? argv[1] : "touch2key Test Touchscreen";
    g_dev_name = dev_name;
    setvbuf(stdout, NULL, _IOLBF, 0);
    ufd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (ufd < 0) { perror("open /dev/uinput"); return 1; }
    ioctl(ufd, UI_SET_EVBIT, EV_KEY);
    ioctl(ufd, UI_SET_KEYBIT, BTN_TOUCH);
    ioctl(ufd, UI_SET_EVBIT, EV_ABS);
    abs_setup(ABS_X, 0, MAXX);
    abs_setup(ABS_Y, 0, MAXY);
    abs_setup(ABS_MT_SLOT, 0, 15);
    abs_setup(ABS_MT_TRACKING_ID, 0, 65535);
    abs_setup(ABS_MT_POSITION_X, 0, MAXX);
    abs_setup(ABS_MT_POSITION_Y, 0, MAXY);
    ioctl(ufd, UI_SET_PROPBIT, INPUT_PROP_DIRECT);
    struct uinput_setup us;
    memset(&us, 0, sizeof(us));
    snprintf(us.name, sizeof(us.name), "%s", dev_name);
    us.id.bustype = BUS_USB;
    us.id.vendor = 0x2717;
    us.id.product = 0x2a01;
    us.id.version = 1;
    if (ioctl(ufd, UI_DEV_SETUP, &us) < 0) { perror("UI_DEV_SETUP"); return 1; }
    if (ioctl(ufd, UI_DEV_CREATE) < 0) { perror("UI_DEV_CREATE"); return 1; }
    char node[64] = "";
    int idx = -1;
    for (int i = 0; i < 100 && idx < 0; i++) {
        idx = find_node(node, sizeof(node));
        if (idx < 0) usleep(10000);
    }
    if (idx < 0) {
        fprintf(stderr, "inject: event node not found\n");
        ioctl(ufd, UI_DEV_DESTROY);
        close(ufd);
        return 1;
    }
    printf("INJECT_NODE %s\n", node);
    fflush(stdout);

    int active[16] = {0};
    int active_count = 0;
    int next_tid = 1;
    char line[256];
    while (fgets(line, sizeof(line), stdin)) {
        char cmd[32];
        int slot = 0;
        double nx = 0, ny = 0;
        if (sscanf(line, "%31s", cmd) != 1) continue;
        if (strcmp(cmd, "down") == 0) {
            if (sscanf(line, "%*s %d %lf %lf", &slot, &nx, &ny) != 3 || slot < 0 || slot >= 16) continue;
            if (active[slot]) continue;
            int x = (int)(nx * MAXX), y = (int)(ny * MAXY);
            if (active_count == 0) emit(EV_KEY, BTN_TOUCH, 1);
            emit(EV_ABS, ABS_MT_SLOT, slot);
            emit(EV_ABS, ABS_MT_TRACKING_ID, next_tid++);
            emit(EV_ABS, ABS_MT_POSITION_X, x);
            emit(EV_ABS, ABS_MT_POSITION_Y, y);
            emit(EV_ABS, ABS_X, x);
            emit(EV_ABS, ABS_Y, y);
            emit(EV_SYN, SYN_REPORT, 0);
            active[slot] = 1;
            active_count++;
        } else if (strcmp(cmd, "move") == 0) {
            if (sscanf(line, "%*s %d %lf %lf", &slot, &nx, &ny) != 3 || slot < 0 || slot >= 16 || !active[slot]) continue;
            int x = (int)(nx * MAXX), y = (int)(ny * MAXY);
            emit(EV_ABS, ABS_MT_SLOT, slot);
            emit(EV_ABS, ABS_MT_POSITION_X, x);
            emit(EV_ABS, ABS_MT_POSITION_Y, y);
            emit(EV_SYN, SYN_REPORT, 0);
        } else if (strcmp(cmd, "up") == 0) {
            if (sscanf(line, "%*s %d", &slot) != 1 || slot < 0 || slot >= 16 || !active[slot]) continue;
            emit(EV_ABS, ABS_MT_SLOT, slot);
            emit(EV_ABS, ABS_MT_TRACKING_ID, -1);
            if (active_count == 1) emit(EV_KEY, BTN_TOUCH, 0);
            emit(EV_SYN, SYN_REPORT, 0);
            active[slot] = 0;
            active_count--;
        } else if (strcmp(cmd, "nap") == 0) {
            int ms = 0;
            if (sscanf(line, "%*s %d", &ms) == 1 && ms > 0) usleep((useconds_t)ms * 1000);
        } else if (strcmp(cmd, "quit") == 0) {
            break;
        }
    }
    ioctl(ufd, UI_DEV_DESTROY);
    close(ufd);
    return 0;
}
