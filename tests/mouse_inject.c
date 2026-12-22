/* Synthetic external mouse for automated touch2key regression tests.
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Creates a relative uinput mouse visible to the outer compositor. Commands
 * are read line-by-line from stdin:
 *   move <dx> <dy>
 *   down <left|right|middle>
 *   up <left|right|middle>
 *   click <left|right|middle> [hold_ms]
 *   nap <ms>
 *   wheel <value>
 *   quit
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

static int parse_button(const char *s)
{
    if (!s) return -1;
    if (strcmp(s, "left") == 0 || strcmp(s, "1") == 0) return BTN_LEFT;
    if (strcmp(s, "right") == 0 || strcmp(s, "3") == 0) return BTN_RIGHT;
    if (strcmp(s, "middle") == 0 || strcmp(s, "2") == 0) return BTN_MIDDLE;
    return -1;
}

static void button_event(int code, int down)
{
    emit(EV_KEY, code, down ? 1 : 0);
    emit(EV_SYN, SYN_REPORT, 0);
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    setvbuf(stdout, NULL, _IOLBF, 0);
    ufd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (ufd < 0) {
        perror("mouse_inject: open /dev/uinput");
        return 1;
    }
    ioctl(ufd, UI_SET_EVBIT, EV_KEY);
    ioctl(ufd, UI_SET_KEYBIT, BTN_LEFT);
    ioctl(ufd, UI_SET_KEYBIT, BTN_RIGHT);
    ioctl(ufd, UI_SET_KEYBIT, BTN_MIDDLE);
    ioctl(ufd, UI_SET_EVBIT, EV_REL);
    ioctl(ufd, UI_SET_RELBIT, REL_X);
    ioctl(ufd, UI_SET_RELBIT, REL_Y);
    ioctl(ufd, UI_SET_RELBIT, REL_WHEEL);
    struct uinput_setup us;
    memset(&us, 0, sizeof(us));
    snprintf(us.name, sizeof(us.name), "touch2key Test Mouse");
    us.id.bustype = BUS_USB;
    us.id.vendor = 0x1209;
    us.id.product = 0x0003;
    us.id.version = 1;
    if (ioctl(ufd, UI_DEV_SETUP, &us) < 0 || ioctl(ufd, UI_DEV_CREATE) < 0) {
        perror("mouse_inject: create device");
        close(ufd);
        return 1;
    }
    usleep(800000);
    printf("MOUSE_READY 1\n");
    fflush(stdout);

    int held = 0;
    char line[256];
    while (fgets(line, sizeof(line), stdin)) {
        char cmd[32], arg[32];
        int a = 0, b = 0;
        if (sscanf(line, "%31s", cmd) != 1) continue;
        if (strcmp(cmd, "move") == 0) {
            if (sscanf(line, "%*s %d %d", &a, &b) == 2) {
                if (a != 0) emit(EV_REL, REL_X, a);
                if (b != 0) emit(EV_REL, REL_Y, b);
                emit(EV_SYN, SYN_REPORT, 0);
            }
        } else if (strcmp(cmd, "wheel") == 0) {
            if (sscanf(line, "%*s %d", &a) == 1 && a != 0) {
                emit(EV_REL, REL_WHEEL, a);
                emit(EV_SYN, SYN_REPORT, 0);
            }
        } else if (strcmp(cmd, "down") == 0) {
            if (sscanf(line, "%*s %31s", arg) == 1) {
                int btn = parse_button(arg);
                if (btn >= 0) { held |= (1 << (btn - BTN_LEFT)); button_event(btn, 1); }
            }
        } else if (strcmp(cmd, "up") == 0) {
            if (sscanf(line, "%*s %31s", arg) == 1) {
                int btn = parse_button(arg);
                if (btn >= 0) { held &= ~(1 << (btn - BTN_LEFT)); button_event(btn, 0); }
            }
        } else if (strcmp(cmd, "click") == 0) {
            int hold = 50;
            if (sscanf(line, "%*s %31s %d", arg, &hold) >= 1) {
                int btn = parse_button(arg);
                if (btn >= 0) {
                    if (hold < 1) hold = 1;
                    button_event(btn, 1);
                    usleep((useconds_t)hold * 1000);
                    button_event(btn, 0);
                }
            }
        } else if (strcmp(cmd, "nap") == 0) {
            if (sscanf(line, "%*s %d", &a) == 1 && a > 0)
                usleep((useconds_t)a * 1000);
        } else if (strcmp(cmd, "quit") == 0) {
            break;
        }
    }
    for (int b = BTN_LEFT; b <= BTN_MIDDLE; b++) {
        if (held & (1 << (b - BTN_LEFT))) button_event(b, 0);
    }
    ioctl(ufd, UI_DEV_DESTROY);
    close(ufd);
    return 0;
}
