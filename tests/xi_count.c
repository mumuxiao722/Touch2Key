/* Test helper: count XInput2 devices on a display. */
#include <X11/Xlib.h>
#include <X11/extensions/XInput2.h>
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv)
{
    const char *dn = argc > 1 ? argv[1] : NULL;
    Display *d = XOpenDisplay(dn);
    if (!d) {
        fprintf(stderr, "xi_count: cannot open display %s\n",
                dn ? dn : "(default)");
        return 1;
    }
    int op, ev, er;
    if (!XQueryExtension(d, "XInputExtension", &op, &ev, &er)) {
        fprintf(stderr, "xi_count: no XInputExtension\n");
        XCloseDisplay(d);
        return 2;
    }
    int maj = 2, min = 2;
    XIQueryVersion(d, &maj, &min);
    int n = 0;
    XIDeviceInfo *dev = XIQueryDevice(d, XIAllDevices, &n);
    int enabled = 0;
    for (int i = 0; i < n; i++)
        if (dev[i].enabled) enabled++;
    printf("total=%d enabled=%d disabled=%d\n", n, enabled, n - enabled);
    XIFreeDeviceInfo(dev);
    XCloseDisplay(d);
    return 0;
}
