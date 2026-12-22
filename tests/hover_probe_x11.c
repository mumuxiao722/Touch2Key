/* X11/XWayland mirror of hover_probe for regression testing nested labwc.
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Logs the same ENTER/LEAVE/MOTION/HOVER/BUTTON event lines as the Wayland
 * hover_probe so the Python regression harness can apply identical assertions
 * to native Wayland and XWayland (Steam-like) clients.
 */
#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>
#include <math.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct probe {
    Display *dpy;
    Window win;
    GC gc;
    int screen;
    int width, height;
    int ready_w, ready_h;
    bool inside;
    bool hover;
    bool pressed;
    bool ready_logged;
    bool log_motion;
    double px, py;
    double lx, ly;
    uint32_t n_enter, n_leave, n_motion, n_hover_on, n_hover_off;
    /* Optional camera -> GUI automation mode (--camera-auto). */
    bool camera_auto;
    bool camera_mode;
    int camera_cycles;
    int camera_done;
    double auto_gui_ms;
    double auto_camera_ms;
    double camera_gui_start_ms;
    double camera_enter_ms;
    Cursor blank_cursor;
    Cursor arrow_cursor;
    bool cam_tracker;
    int last_cam_x, last_cam_y;
    unsigned long recenter_serial;
    bool have_center;
    int center_root_x, center_root_y;
    bool post_warp_pending;
    double post_warp_due_ms;
    bool grab_gui;
    bool grab_done;
    bool floating;
    bool flat;
};

static double mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void log_event(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stdout, "EVENT t=%.3f ", mono_ms());
    vfprintf(stdout, fmt, ap);
    fputc('\n', stdout);
    fflush(stdout);
    va_end(ap);
}

static void probe_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    fputc('\n', stdout);
    fflush(stdout);
}

static void probe_log(const char *fmt, ...);

static bool in_button(const struct probe *p, double x, double y)
{
    if (!p->width || !p->height) return false;
    double bw = (double)p->width * 0.60;
    double bh = (double)p->height * 0.30;
    double bx = ((double)p->width - bw) * 0.5;
    double by = ((double)p->height - bh) * 0.5;
    return x >= bx && x <= bx + bw && y >= by && y <= by + bh;
}

static void update_hover(struct probe *p)
{
    bool h = p->inside && in_button(p, p->lx, p->ly);
    if (h == p->hover) return;
    p->hover = h;
    if (h) p->n_hover_on++;
    else p->n_hover_off++;
    log_event("HOVER %d enters=%u leaves=%u motions=%u on=%u off=%u",
              h ? 1 : 0, p->n_enter, p->n_leave, p->n_motion,
              p->n_hover_on, p->n_hover_off);
}

static void draw(struct probe *p)
{
    if (!p->dpy || !p->win || p->width <= 0 || p->height <= 0) return;
    if (p->camera_auto) {
        XSetForeground(p->dpy, p->gc, 0x18a078);
        XFillRectangle(p->dpy, p->win, p->gc, 0, 0, p->width, p->height);
        XFlush(p->dpy);
        if (!p->ready_logged || p->width != p->ready_w || p->height != p->ready_h) {
            p->ready_logged = true;
            p->ready_w = p->width;
            p->ready_h = p->height;
            if (p->camera_gui_start_ms == 0.0)
                p->camera_gui_start_ms = mono_ms();
            fprintf(stdout,
                    "READY W=%d H=%d cx=0 cy=0 cw=%d ch=%d bg=24,160,120\n",
                    p->width, p->height, p->width, p->height);
            fflush(stdout);
            probe_log("PROBE_MODE mode=gui x=%.1f y=%.1f shown=1",
                      p->px, p->py);
        }
        return;
    }
    if (p->flat) {
        XSetForeground(p->dpy, p->gc, 0x18a078);
        XFillRectangle(p->dpy, p->win, p->gc, 0, 0, p->width, p->height);
        XFlush(p->dpy);
        if (!p->ready_logged || p->width != p->ready_w || p->height != p->ready_h) {
            p->ready_logged = true;
            p->ready_w = p->width;
            p->ready_h = p->height;
            fprintf(stdout,
                    "READY %dx%d button=0,0 0x0 hover=0 bg=24,160,120\n",
                    p->width, p->height);
            fflush(stdout);
        }
        return;
    }
    int bw = (int)lround((double)p->width * 0.60);
    int bh = (int)lround((double)p->height * 0.30);
    int bx = (p->width - bw) / 2;
    int by = (p->height - bh) / 2;
    unsigned long bg = 0x181e30;
    unsigned long fill = p->hover ? 0x28c85a : 0x5f697d;
    if (p->pressed) fill = 0x288ce6;
    XSetForeground(p->dpy, p->gc, bg);
    XFillRectangle(p->dpy, p->win, p->gc, 0, 0, p->width, p->height);
    XSetForeground(p->dpy, p->gc, 0xebebeb);
    XFillRectangle(p->dpy, p->win, p->gc, bx, by, bw, bh);
    XSetForeground(p->dpy, p->gc, fill);
    XFillRectangle(p->dpy, p->win, p->gc, bx + 6, by + 6,
                   bw > 12 ? bw - 12 : bw, bh > 12 ? bh - 12 : bh);
    if (p->inside) {
        int cx = (int)lround(p->lx), cy = (int)lround(p->ly);
        XSetForeground(p->dpy, p->gc, 0xffb41e);
        XDrawLine(p->dpy, p->win, p->gc, cx - 12, cy, cx + 12, cy);
        XDrawLine(p->dpy, p->win, p->gc, cx, cy - 12, cx, cy + 12);
    }
    XFlush(p->dpy);
    if (!p->ready_logged || p->width != p->ready_w || p->height != p->ready_h) {
        p->ready_logged = true;
        p->ready_w = p->width;
        p->ready_h = p->height;
        fprintf(stdout, "READY %dx%d button=%d,%d %dx%d hover=%d\n",
                p->width, p->height, bx, by, bw, bh, p->hover ? 1 : 0);
        fflush(stdout);
    }
}

static unsigned int x_button_code(unsigned int button)
{
    if (button == 1) return 0x110; /* BTN_LEFT */
    if (button == 3) return 0x111; /* BTN_RIGHT */
    if (button == 2) return 0x112; /* BTN_MIDDLE */
    return 0x100 + button;
}

static void ensure_cursors(struct probe *p)
{
    if (!p->blank_cursor) {
        Pixmap pm = XCreatePixmap(p->dpy, p->win, 1, 1, 1);
        XColor black;
        memset(&black, 0, sizeof(black));
        if (pm) {
            p->blank_cursor = XCreatePixmapCursor(p->dpy, pm, pm, &black,
                                                  &black, 0, 0);
            XFreePixmap(p->dpy, pm);
        }
    }
    if (!p->arrow_cursor)
        p->arrow_cursor = XCreateFontCursor(p->dpy, XC_left_ptr);
}

static void query_pointer_root(struct probe *p, int *rx, int *ry)
{
    Window root_ret = 0, child_ret = 0;
    int wx = 0, wy = 0;
    unsigned int mask = 0;
    int x = (int)lround(p->px), y = (int)lround(p->py);
    XQueryPointer(p->dpy, RootWindow(p->dpy, p->screen),
                  &root_ret, &child_ret, &x, &y, &wx, &wy, &mask);
    if (rx) *rx = x;
    if (ry) *ry = y;
}

static void enter_camera(struct probe *p)
{
    Window child;
    int rx = 0, ry = 0;
    if (p->camera_mode) return;
    p->camera_mode = true;
    p->recenter_serial = 0;
    p->camera_enter_ms = mono_ms();
    ensure_cursors(p);
    if (p->blank_cursor)
        XDefineCursor(p->dpy, p->win, p->blank_cursor);
    XGrabPointer(p->dpy, p->win, True,
                 PointerMotionMask | ButtonPressMask | ButtonReleaseMask |
                 EnterWindowMask | LeaveWindowMask,
                 GrabModeAsync, GrabModeAsync, p->win, None, CurrentTime);
    XTranslateCoordinates(p->dpy, p->win, DefaultRootWindow(p->dpy),
                          p->width / 2, p->height / 2, &rx, &ry, &child);
    p->center_root_x = rx;
    p->center_root_y = ry;
    p->have_center = true;
    XWarpPointer(p->dpy, None, p->win, 0, 0, 0, 0,
                 p->width / 2, p->height / 2);
    XFlush(p->dpy);
    query_pointer_root(p, &rx, &ry);
    p->px = rx;
    p->py = ry;
    p->last_cam_x = rx;
    p->last_cam_y = ry;
    p->cam_tracker = true;
    probe_log("PROBE_MODE mode=camera x=%.1f y=%.1f shown=0", p->px, p->py);
}

static void exit_camera(struct probe *p)
{
    int rx = 0, ry = 0;
    if (!p->camera_mode) return;
    p->camera_mode = false;
    /* Some games retain confinement while showing a menu cursor. */
    if (!p->grab_gui)
        XUngrabPointer(p->dpy, CurrentTime);
    if (p->arrow_cursor)
        XDefineCursor(p->dpy, p->win, p->arrow_cursor);
    else
        XUndefineCursor(p->dpy, p->win);
    XFlush(p->dpy);
    query_pointer_root(p, &rx, &ry);
    p->px = rx;
    p->py = ry;
    p->camera_done++;
    if (p->camera_cycles > 1 && p->camera_done < p->camera_cycles)
        p->camera_gui_start_ms = mono_ms();
    else
        p->camera_gui_start_ms = 0.0;
    probe_log("PROBE_MODE mode=gui x=%.1f y=%.1f shown=1", p->px, p->py);
    if (p->camera_auto) {
        /* Real XWayland games often reposition the X pointer shortly after
         * leaving a locked camera (e.g. WarpPointer while switching to a
         * menu). Schedule an asynchronous warp after cursor restoration so
         * the overlay must re-sync even if input/cursor activity is recent. */
        p->post_warp_pending = true;
        p->post_warp_due_ms = mono_ms() + 1100.0;
    }
}

static void handle_event(struct probe *p, XEvent *e)
{
    switch (e->type) {
    case Expose:
        draw(p);
        if (p->grab_gui && !p->camera_auto && !p->grab_done) {
            p->grab_done = true;
            XGrabPointer(p->dpy, p->win, True,
                         PointerMotionMask | ButtonPressMask | ButtonReleaseMask |
                         EnterWindowMask | LeaveWindowMask,
                         GrabModeAsync, GrabModeAsync, p->win, None,
                         CurrentTime);
            XFlush(p->dpy);
        }
        break;
    case ConfigureNotify:
        if (e->xconfigure.width > 0 && e->xconfigure.height > 0) {
            p->width = e->xconfigure.width;
            p->height = e->xconfigure.height;
            draw(p);
        }
        break;
    case EnterNotify:
        p->inside = true;
        p->lx = e->xcrossing.x;
        p->ly = e->xcrossing.y;
        p->px = e->xcrossing.x_root;
        p->py = e->xcrossing.y_root;
        if (p->camera_auto) break;
        p->n_enter++;
        log_event("ENTER x=%.1f y=%.1f enters=%u leaves=%u motions=%u",
                  p->px, p->py, p->n_enter, p->n_leave, p->n_motion);
        update_hover(p);
        draw(p);
        break;
    case LeaveNotify:
        p->inside = false;
        if (p->camera_auto) break;
        p->n_leave++;
        log_event("LEAVE enters=%u leaves=%u motions=%u hover=%d",
                  p->n_enter, p->n_leave, p->n_motion, p->hover ? 1 : 0);
        update_hover(p);
        draw(p);
        break;
    case MotionNotify:
        if (p->camera_auto) {
            if (p->camera_mode) {
                int rx = e->xmotion.x_root;
                int ry = e->xmotion.y_root;
                if (!p->cam_tracker) {
                    p->last_cam_x = rx;
                    p->last_cam_y = ry;
                    p->cam_tracker = true;
                    break;
                }
                /* Motion already queued before XWarpPointer still uses the
                 * previous origin. Only change baseline once the server has
                 * processed the request, even when several moves arrive at once. */
                if (p->recenter_serial && e->xmotion.serial >= p->recenter_serial) {
                    p->last_cam_x = p->center_root_x;
                    p->last_cam_y = p->center_root_y;
                    p->recenter_serial = 0;
                }
                int dx = rx - p->last_cam_x;
                int dy = ry - p->last_cam_y;
                if (dx == 0 && dy == 0) break;
                p->last_cam_x = rx;
                p->last_cam_y = ry;
                p->px = rx;
                p->py = ry;
                probe_log("PROBE_CAMERA dx=%d dy=%d x=%.1f y=%.1f",
                          dx, dy, p->px, p->py);
                if (p->have_center && !p->recenter_serial &&
                    (abs(rx - p->center_root_x) > 240 ||
                     abs(ry - p->center_root_y) > 160)) {
                    p->recenter_serial = NextRequest(p->dpy);
                    XWarpPointer(p->dpy, None, p->win, 0, 0, 0, 0,
                                 p->width / 2, p->height / 2);
                }
            } else {
                p->lx = e->xmotion.x;
                p->ly = e->xmotion.y;
                p->px = e->xmotion.x_root;
                p->py = e->xmotion.y_root;
                probe_log("PROBE_MOTION x=%.1f y=%.1f mode=gui",
                          p->px, p->py);
            }
            break;
        }
        p->lx = e->xmotion.x;
        p->ly = e->xmotion.y;
        p->px = e->xmotion.x_root;
        p->py = e->xmotion.y_root;
        p->n_motion++;
        if (p->log_motion || p->n_motion <= 20) {
            bool h = p->inside && in_button(p, p->lx, p->ly);
            log_event("MOTION x=%.1f y=%.1f hover=%d enters=%u leaves=%u motions=%u",
                      p->px, p->py, h ? 1 : 0, p->n_enter, p->n_leave, p->n_motion);
        }
        update_hover(p);
        draw(p);
        break;
    case ButtonPress:
    case ButtonRelease: {
        p->lx = e->xbutton.x;
        p->ly = e->xbutton.y;
        p->px = e->xbutton.x_root;
        p->py = e->xbutton.y_root;
        bool down = e->type == ButtonPress;
        unsigned int xb = e->xbutton.button;
        if (xb >= 4 && xb <= 7) {
            if (down) {
                uint32_t axis = (xb >= 6) ? 1u : 0u;
                double val = (xb == 4 || xb == 6) ? -1.0 : 1.0;
                if (p->camera_auto)
                    probe_log("PROBE_AXIS axis=%u value=%.3f", axis, val);
                else
                    log_event("AXIS axis=%u value=%.3f", axis, val);
            }
            break;
        }
        if (p->camera_auto) {
            probe_log("PROBE_BUTTON b=0x%x state=%s x=%.1f y=%.1f",
                      x_button_code(e->xbutton.button),
                      down ? "down" : "up", p->px, p->py);
            break;
        }
        p->pressed = down;
        log_event("BUTTON b=0x%x state=%s x=%.1f y=%.1f hover=%d",
                  x_button_code(e->xbutton.button), down ? "down" : "up",
                  p->px, p->py, p->hover ? 1 : 0);
        draw(p);
        break;
    }
    case DestroyNotify:
        break;
    default:
        break;
    }
}

int main(int argc, char **argv)
{
    struct probe p;
    memset(&p, 0, sizeof(p));
    p.auto_gui_ms = 1000.0;
    p.auto_camera_ms = 3000.0;
    p.camera_cycles = 1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--motion") == 0) p.log_motion = true;
        else if (strcmp(argv[i], "--camera-auto") == 0) p.camera_auto = true;
        else if (strcmp(argv[i], "--grab-gui") == 0) p.grab_gui = true;
        else if (strcmp(argv[i], "--floating") == 0) p.floating = true;
        else if (strcmp(argv[i], "--flat") == 0) p.flat = true;
        else if (strcmp(argv[i], "--auto-gui-ms") == 0 && i + 1 < argc)
            p.auto_gui_ms = atof(argv[++i]);
        else if (strcmp(argv[i], "--auto-camera-ms") == 0 && i + 1 < argc)
            p.auto_camera_ms = atof(argv[++i]);
        else if (strcmp(argv[i], "--camera-cycles") == 0 && i + 1 < argc)
            p.camera_cycles = atoi(argv[++i]);
        else if (strcmp(argv[i], "--help") == 0) {
            printf("usage: %s [--motion] [--camera-auto] [--grab-gui] [--floating] [--flat]\n", argv[0]);
            return 0;
        }
    }
    p.dpy = XOpenDisplay(NULL);
    if (!p.dpy) {
        fprintf(stderr, "hover_probe_x11: cannot open DISPLAY\n");
        return 1;
    }
    p.screen = DefaultScreen(p.dpy);
    Window root = RootWindow(p.dpy, p.screen);
    p.width = DisplayWidth(p.dpy, p.screen);
    p.height = DisplayHeight(p.dpy, p.screen);
    if (p.floating) {
        p.width = p.width * 3 / 5;
        p.height = p.height * 3 / 5;
    }
    p.win = XCreateSimpleWindow(p.dpy, root, 0, 0, (unsigned)p.width,
                                (unsigned)p.height, 0, 0, 0x181e30);
    XStoreName(p.dpy, p.win, "hover_probe_x11");
    XClassHint ch;
    ch.res_name = (char *)"hover_probe_x11";
    ch.res_class = (char *)"HoverProbeX11";
    XSetClassHint(p.dpy, p.win, &ch);
    XSelectInput(p.dpy, p.win,
                 PointerMotionMask | ButtonPressMask | ButtonReleaseMask |
                 EnterWindowMask | LeaveWindowMask | ExposureMask |
                 StructureNotifyMask);
    p.gc = XCreateGC(p.dpy, p.win, 0, NULL);
    if (p.floating) {
        Atom wm_type = XInternAtom(p.dpy, "_NET_WM_WINDOW_TYPE", False);
        Atom dlg = XInternAtom(p.dpy, "_NET_WM_WINDOW_TYPE_DIALOG", False);
        if (wm_type != None && dlg != None) {
            XChangeProperty(p.dpy, p.win, wm_type, XA_ATOM, 32,
                            PropModeReplace, (unsigned char *)&dlg, 1);
        }
    } else {
        Atom wm_state = XInternAtom(p.dpy, "_NET_WM_STATE", False);
        Atom full = XInternAtom(p.dpy, "_NET_WM_STATE_FULLSCREEN", False);
        if (wm_state != None && full != None) {
            XChangeProperty(p.dpy, p.win, wm_state, XA_ATOM, 32,
                            PropModeReplace, (unsigned char *)&full, 1);
        }
    }
    XMapWindow(p.dpy, p.win);
    XFlush(p.dpy);
    double last_damage = 0;
    for (;;) {
        if (!p.camera_auto && !p.flat) {
            XEvent e;
            XNextEvent(p.dpy, &e);
            if (e.type == DestroyNotify) return 0;
            handle_event(&p, &e);
            continue;
        }
        double now = mono_ms();
        /* On a static menu Sway may defer screencopy until the next
         * damaged frame, which can be the cursor idle timeout itself.
         * Repaint a tiny patch in the existing flat background color. */
        if ((p.flat || p.grab_gui) && p.ready_logged && now - last_damage >= 80) {
            XFillRectangle(p.dpy, p.win, p.gc, 0, 0, 4, 4);
            XFlush(p.dpy);
            last_damage = now;
        }
        if (p.camera_auto && !p.camera_mode && p.ready_logged && p.camera_gui_start_ms > 0.0 &&
            now - p.camera_gui_start_ms >= p.auto_gui_ms) {
            enter_camera(&p);
        } else if (p.camera_mode &&
                   now - p.camera_enter_ms >= p.auto_camera_ms) {
            exit_camera(&p);
        }
        if (p.post_warp_pending && mono_ms() >= p.post_warp_due_ms) {
            p.post_warp_pending = false;
            int tx = p.width / 2 + 13;
            int ty = p.height / 2 + 13;
            int rx = 0, ry = 0;
            XWarpPointer(p.dpy, None, p.win, 0, 0, 0, 0, tx, ty);
            XFlush(p.dpy);
            query_pointer_root(&p, &rx, &ry);
            p.px = rx;
            p.py = ry;
            p.lx = tx;
            p.ly = ty;
            probe_log("PROBE_MOTION x=%.1f y=%.1f mode=gui",
                      p.px, p.py);
        }
        while (XPending(p.dpy)) {
            XEvent e;
            XNextEvent(p.dpy, &e);
            if (e.type == DestroyNotify) return 0;
            handle_event(&p, &e);
        }
        struct pollfd pfd;
        pfd.fd = ConnectionNumber(p.dpy);
        pfd.events = POLLIN;
        pfd.revents = 0;
        poll(&pfd, 1, 20);
    }
}
