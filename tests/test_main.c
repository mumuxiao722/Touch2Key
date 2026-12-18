/* touch2key unit/integration tests (no physical device required).
 * SPDX-License-Identifier: GPL-3.0-only
 */
#define _GNU_SOURCE
#include "config.h"
#include "input.h"
#include "json.h"
#include "output.h"
#include "probe.h"
#include "render.h"
#include "semantics.h"
#include "state.h"
#include "util.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond, fmt, ...) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: " fmt "\n", __func__, __LINE__, ##__VA_ARGS__); \
    } \
} while (0)

static const char *test_layout_json =
"{"
" \"schema\":\"touch2key.layout\",\"version\":1,\"name\":\"unit-test\",\"hint_skin\":\"xbox\",\"combo_delay_ms\":30,"
" \"controllers\":["
"  {\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"uinput\",\"primary\":true},"
"  {\"id\":\"kbd0\",\"type\":\"keyboard\",\"backend\":\"uinput\"},"
"  {\"id\":\"mouse0\",\"type\":\"mouse\",\"backend\":\"touchpad-worker\"}"
" ],"
" \"orientations\":{"
"  \"landscape\":{\"touch_rotation\":0,\"layers\":["
"   {\"id\":\"main\",\"uuid\":\"u-main\",\"visible_when\":\"always\",\"controls\":["
"    {\"id\":\"a\",\"uuid\":\"u-a\",\"type\":\"button\",\"label\":\"A\",\"rect\":{\"x\":0.8,\"y\":0.6,\"w\":0.2,\"h\":0.2},\"bind\":{\"device\":\"pad0\",\"semantic\":\"south\"}},"
"    {\"id\":\"stick\",\"uuid\":\"u-stick\",\"type\":\"joystick\",\"rect\":{\"x\":0.02,\"y\":0.5,\"w\":0.3,\"h\":0.4},\"bind\":{\"device\":\"pad0\",\"semantic\":\"left_stick\"},\"deadzone\":0.08},"
"    {\"id\":\"dpad\",\"uuid\":\"u-dpad\",\"type\":\"dpad\",\"rect\":{\"x\":0.3,\"y\":0.5,\"w\":0.2,\"h\":0.2},\"bind\":{\"device\":\"pad0\",\"semantic\":\"dpad\"},\"deadzone\":0.3,\"hysteresis_deg\":12.0},"
"    {\"id\":\"tp\",\"uuid\":\"u-tp\",\"type\":\"touchpad\",\"rect\":{\"x\":0.4,\"y\":0.7,\"w\":0.2,\"h\":0.2},\"bind\":{\"device\":\"mouse0\",\"semantic\":\"touchpad\"}},"
"    {\"id\":\"k\",\"uuid\":\"u-k\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},\"bind\":{\"device\":\"kbd0\",\"semantic\":\"space\"}},"
"    {\"id\":\"combo\",\"uuid\":\"u-combo\",\"type\":\"button\",\"rect\":{\"x\":0.25,\"y\":0.1,\"w\":0.1,\"h\":0.1},\"bind\":{\"device\":\"kbd0\",\"semantic\":\"combo:left_ctrl+c\"}},"
"    {\"id\":\"ml\",\"uuid\":\"u-ml\",\"type\":\"button\",\"rect\":{\"x\":0.6,\"y\":0.1,\"w\":0.1,\"h\":0.1},\"bind\":{\"device\":\"mouse0\",\"semantic\":\"left_button\"}},"
"    {\"id\":\"menu\",\"uuid\":\"u-menu\",\"type\":\"layer_switch_button\",\"rect\":{\"x\":0.8,\"y\":0.1,\"w\":0.1,\"h\":0.1},\"target_layer\":\"gui\"}"
"   ]},"
"   {\"id\":\"gui\",\"uuid\":\"u-gui\",\"visible_when\":\"layer_active:gui\",\"controls\":["
"    {\"id\":\"resume\",\"uuid\":\"u-resume\",\"type\":\"layer_switch_button\",\"rect\":{\"x\":0.1,\"y\":0.4,\"w\":0.2,\"h\":0.2},\"target_layer\":\"main\"},"
"    {\"id\":\"exit\",\"uuid\":\"u-exit\",\"type\":\"button\",\"rect\":{\"x\":0.4,\"y\":0.4,\"w\":0.2,\"h\":0.2},\"action\":\"exit_session\"}"
"   ]}"
"  ]},"
"  \"portrait\":{\"touch_rotation\":90,\"layers\":["
"   {\"id\":\"main\",\"uuid\":\"u-pmain\",\"visible_when\":\"always\",\"controls\":["
"    {\"id\":\"pbtn\",\"uuid\":\"u-pbtn\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.2,\"h\":0.2},\"bind\":{\"device\":\"pad0\",\"semantic\":\"south\"}}"
"   ]}"
"  ]}"
" }"
"}";

struct test_env {
    struct t2k_config cfg;
    struct t2k_state state;
    struct t2k_outputs out;
    struct t2k_input in;
    struct t2k_worker worker;
    int sv[2];
    int exit_count;
};

static const struct t2k_control *find_ctl(struct t2k_config *cfg, int oi, const char *layer_id, const char *ctl_id)
{
    if (oi < 0 || oi >= cfg->n_orientations) return NULL;
    struct t2k_orientation *o = &cfg->orientations[oi];
    int li = t2k_config_find_layer(o, layer_id);
    if (li < 0) return NULL;
    struct t2k_layer *l = &o->layers[li];
    for (int i = 0; i < l->n_controls; i++)
        if (strcmp(l->controls[i].id, ctl_id) == 0) return &l->controls[i];
    return NULL;
}

static void test_exit_cb(void *ud)
{
    int *cnt = ud;
    (*cnt)++;
}

static void env_init(struct test_env *e, const char *json, int w, int h, bool default_test)
{
    memset(e, 0, sizeof(*e));
    char err[512] = "";
    if (default_test) {
        CHECK(t2k_config_load("layouts/default.json", &e->cfg, err, sizeof(err)) == 0,
              "load default layout failed: %s", err);
    } else {
        CHECK(t2k_config_parse(json, &e->cfg, err, sizeof(err)) == 0,
              "parse test layout failed: %s", err);
    }
    t2k_state_init(&e->state, &e->cfg);
    t2k_state_set_screen(&e->state, &e->cfg, w, h);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, e->sv) == 0, "socketpair failed");
    int fl = fcntl(e->sv[1], F_GETFL, 0);
    fcntl(e->sv[1], F_SETFL, fl | O_NONBLOCK);
    memset(&e->worker, 0, sizeof(e->worker));
    e->worker.fd = e->sv[0];
    e->worker.pid = -1;
    CHECK(t2k_outputs_open(&e->out, NULL, true, err, sizeof(err)) == 0, "outputs open record: %s", err);
    t2k_input_init(&e->in, &e->cfg, &e->state, &e->out, &e->worker);
    t2k_input_set_exit_cb(&e->in, test_exit_cb, &e->exit_count);
    /* initialize input engine's resize baseline */
    t2k_input_tick(&e->in, t2k_mono_ms());
}

static void env_free(struct test_env *e)
{
    t2k_outputs_close(&e->out);
    close(e->sv[0]);
    close(e->sv[1]);
    t2k_state_destroy(&e->state);
    t2k_config_free(&e->cfg);
}

static void touch_down(struct test_env *e, int slot, double px, double py,
                       int tid, double w, double h, uint64_t now)
{
    (void)tid; (void)w; (void)h;
    t2k_input_touch_down(&e->in, slot, px, py);
    t2k_input_touch_frame(&e->in, now);
}

static void touch_move(struct test_env *e, int slot, double px, double py,
                       double w, double h, uint64_t now)
{
    (void)w; (void)h;
    t2k_input_touch_move(&e->in, slot, px, py);
    t2k_input_touch_frame(&e->in, now);
}

static void touch_up(struct test_env *e, int slot, uint64_t now)
{
    t2k_input_touch_up(&e->in, slot);
    t2k_input_touch_frame(&e->in, now);
}

static int count_rec(const struct t2k_outputs *o, int dev, int type, int code, int value, int from)
{
    int n = 0;
    for (int i = from; i < o->nrec; i++) {
        const struct t2k_out_rec *r = &o->rec[i];
        if (r->dev == dev && r->type == type && r->code == code && r->value == value) n++;
    }
    return n;
}

static int last_rec_value(const struct t2k_outputs *o, int dev, int type, int code, int from)
{
    for (int i = o->nrec - 1; i >= from; i--) {
        const struct t2k_out_rec *r = &o->rec[i];
        if (r->dev == dev && r->type == type && r->code == code) return r->value;
    }
    return -99999;
}

static int rec_axis(const struct t2k_outputs *o, int dev, int type, int code, int from)
{
    int v = last_rec_value(o, dev, type, code, from);
    return v == -99999 ? 0 : v;
}

static int find_rec_index(const struct t2k_outputs *o, int dev, int type, int code, int value, int from)
{
    for (int i = from; i < o->nrec; i++) {
        const struct t2k_out_rec *r = &o->rec[i];
        if (r->dev == dev && r->type == type && r->code == code && r->value == value) return i;
    }
    return -1;
}

static struct te_msg read_tp_msg(struct test_env *e, bool *ok)
{
    struct te_msg m;
    memset(&m, 0, sizeof(m));
    ssize_t n = read(e->sv[1], &m, sizeof(m));
    *ok = (n == (ssize_t)sizeof(m));
    return m;
}

/* ---------------- tests ---------------- */

static void test_json_parser(void)
{
    char err[256] = "";
    struct json_value *v = json_parse("{\"a\":[1,true,\"x\\n\\u4e2d\"],\"b\":null,\"c\":-2.5}", err, sizeof(err));
    CHECK(v != NULL, "json parse failed: %s", err);
    if (!v) return;
    const struct json_value *a = json_object_get(v, "a");
    CHECK(a && a->type == JSON_ARRAY && a->u.array.count == 3, "json array");
    CHECK(a && a->u.array.items[2]->type == JSON_STRING &&
          strcmp(a->u.array.items[2]->u.string, "x\n中") == 0, "json escapes/utf8");
    double d = 0;
    CHECK(json_get_number(v, "c", &d) && fabs(d + 2.5) < 1e-9, "json number");
    json_free(v);
    v = json_parse("{\"a\":1} trailing", err, sizeof(err));
    CHECK(v == NULL, "json trailing data rejected");
    v = json_parse("[1,2", err, sizeof(err));
    CHECK(v == NULL, "json truncated rejected");
}

static void test_config_validation(void)
{
    char err[512] = "";
    struct t2k_config cfg;
    CHECK(t2k_config_parse(test_layout_json, &cfg, err, sizeof(err)) == 0, "test layout parse: %s", err);
    CHECK(cfg.n_controllers == 3 && cfg.gamepad_controller == 0 && cfg.kbd_controller == 1 && cfg.mouse_controller == 2,
          "controller indices");
    const struct t2k_control *c = find_ctl(&cfg, 0, "main", "a");
    CHECK(c && c->action.kind == ACT_PAD_KEY && c->action.key_code == BTN_SOUTH, "A -> BTN_SOUTH");
    c = find_ctl(&cfg, 0, "main", "combo");
    CHECK(c && c->action.kind == ACT_COMBO && c->action.combo_len == 2 &&
          c->action.combo_keys[0] == KEY_LEFTCTRL && c->action.combo_keys[1] == KEY_C &&
          c->action.combo_delay_ms == 30,
          "combo parse kind=%d len=%d k0=%d k1=%d delay=%d",
          c ? c->action.kind : -1, c ? c->action.combo_len : -1,
          c ? c->action.combo_keys[0] : -1, c ? c->action.combo_keys[1] : -1,
          c ? c->action.combo_delay_ms : -1);
    c = find_ctl(&cfg, 0, "main", "menu");
    CHECK(c && c->type == CTL_LAYER_SWITCH && strcmp(c->target_layer, "gui") == 0, "layer switch parse");
    c = find_ctl(&cfg, 0, "gui", "exit");
    CHECK(c && c->action.kind == ACT_EXIT, "exit action parse");
    CHECK(t2k_config_orientation_index(&cfg, 1000, 500) == 0, "orientation landscape");
    CHECK(t2k_config_orientation_index(&cfg, 500, 1000) == 1, "orientation portrait");
    t2k_config_free(&cfg);

    const char *p0_like_ps5 =
        "{\"schema\":\"touch2key.layout\",\"version\":1,\"controllers\":["
        "{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"uinput\"},"
        "{\"id\":\"pad1\",\"type\":\"ps5\",\"backend\":\"usbip\"}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\",\"visible_when\":\"always\",\"controls\":[]}]}}}";
    CHECK(t2k_config_parse(p0_like_ps5, &cfg, err, sizeof(err)) < 0 && strstr(err, "USBIP") != NULL,
          "rejects PS5 USBIP controller (%s)", err);

    const char *two_pads =
        "{\"schema\":\"touch2key.layout\",\"version\":1,\"controllers\":["
        "{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"uinput\"},"
        "{\"id\":\"pad1\",\"type\":\"xbox\",\"backend\":\"uinput\"}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\",\"visible_when\":\"always\",\"controls\":[]}]}}}";
    CHECK(t2k_config_parse(two_pads, &cfg, err, sizeof(err)) < 0 && strstr(err, "multi-gamepad") != NULL,
          "rejects multi-gamepad (%s)", err);

    const char *bad_sem =
        "{\"schema\":\"touch2key.layout\",\"version\":1,\"controllers\":["
        "{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"uinput\"}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\",\"visible_when\":\"always\",\"controls\":["
        "{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},\"bind\":{\"device\":\"pad0\",\"semantic\":\"bogus\"}}]}]}}}";
    CHECK(t2k_config_parse(bad_sem, &cfg, err, sizeof(err)) < 0, "rejects unknown semantic");

    const char *bad_target =
        "{\"schema\":\"touch2key.layout\",\"version\":1,\"controllers\":["
        "{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"uinput\"}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\",\"visible_when\":\"always\",\"controls\":["
        "{\"id\":\"menu\",\"uuid\":\"u\",\"type\":\"layer_switch_button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},\"target_layer\":\"nope\"}]}]}}}";
    CHECK(t2k_config_parse(bad_target, &cfg, err, sizeof(err)) < 0, "rejects missing layer target");

    const char *bad_visible =
        "{\"schema\":\"touch2key.layout\",\"version\":1,\"controllers\":["
        "{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"uinput\"}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\",\"visible_when\":\"layer_active:ghost\",\"controls\":[]}]}}}";
    CHECK(t2k_config_parse(bad_visible, &cfg, err, sizeof(err)) < 0, "rejects bad visible_when");

    const char *bad_touchpad =
        "{\"schema\":\"touch2key.layout\",\"version\":1,\"controllers\":["
        "{\"id\":\"mouse0\",\"type\":\"mouse\",\"backend\":\"touchpad-worker\"}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\",\"visible_when\":\"always\",\"controls\":["
        "{\"id\":\"tp\",\"uuid\":\"u\",\"type\":\"touchpad\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},\"bind\":{\"device\":\"mouse0\",\"semantic\":\"left_button\"}}]}]}}}";
    CHECK(t2k_config_parse(bad_touchpad, &cfg, err, sizeof(err)) < 0, "rejects touchpad bound to button");

    const char *bad_rect =
        "{\"schema\":\"touch2key.layout\",\"version\":1,\"controllers\":["
        "{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"uinput\"}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\",\"visible_when\":\"always\",\"controls\":["
        "{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1,\"size_relative_to\":\"width\"},\"bind\":{\"device\":\"pad0\",\"semantic\":\"south\"}}]}]}}}";
    CHECK(t2k_config_parse(bad_rect, &cfg, err, sizeof(err)) < 0, "rejects unsupported size_relative_to");

    struct t2k_config defcfg;
    CHECK(t2k_config_load("layouts/default.json", &defcfg, err, sizeof(err)) == 0, "default layout validates: %s", err);
    CHECK(defcfg.orientations[0].n_controls == 22, "default landscape controls=%d", defcfg.orientations[0].n_controls);
    t2k_config_free(&defcfg);
}

static void test_button_refcount_and_slip(void)
{
    struct test_env e;
    env_init(&e, test_layout_json, 1000, 500, false);
    uint64_t t = 1000;
    /* A center is ~ (850, 350) */
    touch_down(&e, 0, 850, 350, 10, 1000, 500, t);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 1, 0) == 1, "button press emitted once");
    touch_down(&e, 1, 820, 330, 11, 1000, 500, t + 5);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 1, 0) == 1, "second finger refcount holds single press");
    CHECK(e.state.orients[0].ctls[0].press_count == 2, "visual press_count=2");
    touch_up(&e, 0, t + 10);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 0, 0) == 0, "no release while second finger holds");
    touch_up(&e, 1, t + 15);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 0, 0) == 1, "release once after both fingers lifted");

    /* slip cancel: finger slides outside rect + slip_margin (0.04*500=20px) */
    int mark = e.out.nrec;
    touch_down(&e, 2, 850, 350, 12, 1000, 500, t + 20);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 1, mark) == 1, "slip test press");
    touch_move(&e, 2, 950, 350, 1000, 500, t + 25);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 0, mark) == 1, "slip cancel releases output");
    CHECK(e.state.orients[0].ctls[0].press_count == 0, "slip cancel visual released");
    int mark2 = e.out.nrec;
    touch_move(&e, 2, 850, 350, 1000, 500, t + 30);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 1, mark2) == 0, "canceled finger does not re-press");
    touch_up(&e, 2, t + 35);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 0, mark2) == 0, "canceled up does not double release");
    CHECK(e.state.orients[0].ctls[0].active_count == 0, "active_count back to 0");
    env_free(&e);
}

static void test_joystick_dpad(void)
{
    struct test_env e;
    env_init(&e, test_layout_json, 1000, 500, false);
    uint64_t t = 2000;
    /* joystick rect px x=20..170 y=250..450, radius=75, floating origin at touch */
    int mark = e.out.nrec;
    touch_down(&e, 0, 95, 350, 20, 1000, 500, t);
    CHECK(count_rec(&e.out, 1, EV_ABS, ABS_X, 0, mark) == 0, "stick starts neutral no jump");
    touch_move(&e, 0, 95 + 75, 350, 1000, 500, t + 5);
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_X, mark) > 32000, "stick right -> ABS_X max (%d)",
          last_rec_value(&e.out, 1, EV_ABS, ABS_X, mark));
    CHECK(rec_axis(&e.out, 1, EV_ABS, ABS_Y, mark) == 0, "stick Y neutral");
    touch_move(&e, 0, 95 + 2, 350, 1000, 500, t + 10);
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_X, mark) == 0, "inside deadzone -> 0");
    touch_move(&e, 0, 95 + 53, 350 - 53, 1000, 500, t + 15);
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_X, mark) > 10000, "diag X positive");
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_Y, mark) < -10000, "diag Y negative (up)");
    /* second finger on occupied joystick ignored */
    int mark2 = e.out.nrec;
    touch_down(&e, 1, 60, 320, 21, 1000, 500, t + 20);
    touch_up(&e, 1, t + 25);
    CHECK(count_rec(&e.out, 1, EV_ABS, ABS_X, 0, mark2) == 0, "second finger does not take over active stick");
    touch_up(&e, 0, t + 30);
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_X, mark) == 0 &&
          last_rec_value(&e.out, 1, EV_ABS, ABS_Y, mark) == 0, "stick release neutral");

    /* dpad rect px x=300..400 y=250..350, center (350,300), radius 50 */
    mark = e.out.nrec;
    touch_down(&e, 2, 350, 300, 22, 1000, 500, t + 40);
    CHECK(rec_axis(&e.out, 1, EV_ABS, ABS_HAT0X, mark) == 0 &&
          rec_axis(&e.out, 1, EV_ABS, ABS_HAT0Y, mark) == 0, "dpad center neutral");
    touch_move(&e, 2, 350 + 40, 300, 1000, 500, t + 45);
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_HAT0X, mark) == 1 &&
          rec_axis(&e.out, 1, EV_ABS, ABS_HAT0Y, mark) == 0, "dpad right");
    /* 30 degrees from right: within 22.5+12=34.5 hysteresis -> stay right */
    touch_move(&e, 2, 350 + 40 * cos(30.0 * M_PI / 180.0), 300 + 40 * sin(30.0 * M_PI / 180.0),
               1000, 500, t + 50);
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_HAT0X, mark) == 1 &&
          rec_axis(&e.out, 1, EV_ABS, ABS_HAT0Y, mark) == 0, "dpad hysteresis holds right at 30deg");
    /* 45 degrees: switch to down-right */
    touch_move(&e, 2, 350 + 35, 300 + 35, 1000, 500, t + 55);
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_HAT0X, mark) == 1 &&
          last_rec_value(&e.out, 1, EV_ABS, ABS_HAT0Y, mark) == 1, "dpad switches to diagonal");
    /* 22 degrees from right (diff 23 < 34.5) stays diagonal */
    touch_move(&e, 2, 350 + 40 * cos(22.0 * M_PI / 180.0), 300 + 40 * sin(22.0 * M_PI / 180.0),
               1000, 500, t + 60);
    CHECK(rec_axis(&e.out, 1, EV_ABS, ABS_HAT0Y, mark) == 1, "dpad hysteresis holds diagonal");
    /* 5 degrees from right (diff 40 > 34.5) switches to right */
    touch_move(&e, 2, 350 + 40 * cos(5.0 * M_PI / 180.0), 300 + 40 * sin(5.0 * M_PI / 180.0),
               1000, 500, t + 65);
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_HAT0X, mark) == 1 &&
          last_rec_value(&e.out, 1, EV_ABS, ABS_HAT0Y, mark) == 0, "dpad switches back to right");
    /* below release threshold 0.3*0.6*50 = 9px */
    touch_move(&e, 2, 350 + 5, 300, 1000, 500, t + 70);
    CHECK(rec_axis(&e.out, 1, EV_ABS, ABS_HAT0X, mark) == 0 &&
          rec_axis(&e.out, 1, EV_ABS, ABS_HAT0Y, mark) == 0, "dpad releases below threshold");
    touch_up(&e, 2, t + 75);
    env_free(&e);
}

static void test_touchpad_mouse(void)
{
    struct test_env e;
    env_init(&e, test_layout_json, 1000, 500, false);
    uint64_t t = 3000;
    bool ok = false;
    /* touchpad rect px x=400..500 y=350..450 */
    touch_down(&e, 2, 410, 370, 30, 1000, 500, t);
    struct te_msg m = read_tp_msg(&e, &ok);
    CHECK(ok && m.magic == TE_IPC_MAGIC && m.type == TE_MSG_SLOT_DOWN && m.x == 10 && m.y == 20,
          "touchpad down local coords got slot=%d x=%d y=%d ok=%d", m.slot, m.x, m.y, ok);
    int tp_slot_a = m.slot;
    touch_move(&e, 2, 450, 390, 1000, 500, t + 5);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_MOVE && m.x == 50 && m.y == 40, "touchpad move local coords x=%d y=%d", m.x, m.y);
    /* second finger on touchpad via another slot */
    touch_down(&e, 5, 430, 380, 31, 1000, 500, t + 10);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_DOWN && m.slot != tp_slot_a && m.x == 30 && m.y == 30, "second touchpad finger routed");
    touch_up(&e, 2, t + 15);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_UP && m.slot == tp_slot_a, "touchpad up");
    touch_up(&e, 5, t + 20);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_UP && m.slot != tp_slot_a, "second touchpad up");

    /* explicit mouse button via worker IPC (recorded dev=2) */
    int mark = e.out.nrec;
    touch_down(&e, 0, 625, 75, 32, 1000, 500, t + 30);
    CHECK(count_rec(&e.out, 2, EV_KEY, BTN_LEFT, 1, mark) == 1, "mouse left press recorded");
    touch_down(&e, 1, 630, 80, 33, 1000, 500, t + 35);
    CHECK(count_rec(&e.out, 2, EV_KEY, BTN_LEFT, 1, mark) == 1, "mouse button refcount single press");
    touch_up(&e, 0, t + 40);
    CHECK(count_rec(&e.out, 2, EV_KEY, BTN_LEFT, 0, mark) == 0, "mouse refcount no early release");
    touch_up(&e, 1, t + 45);
    CHECK(count_rec(&e.out, 2, EV_KEY, BTN_LEFT, 0, mark) == 1, "mouse release once");

    /* empty area (no control) is automatically routed to touchpad worker */
    bool ok2 = false;
    touch_down(&e, 7, 500, 120, 34, 1000, 500, t + 50);
    m = read_tp_msg(&e, &ok2);
    CHECK(ok2 && m.type == TE_MSG_SLOT_DOWN && m.x == 500 && m.y == 120,
          "empty-area touch down -> worker touchpad (%d,%d)", m.x, m.y);
    int bg_slot = m.slot;
    touch_move(&e, 7, 550, 140, 1000, 500, t + 55);
    m = read_tp_msg(&e, &ok2);
    CHECK(ok2 && m.type == TE_MSG_SLOT_MOVE && m.slot == bg_slot && m.x == 550 && m.y == 140,
          "empty-area touch move -> worker touchpad (%d,%d)", m.x, m.y);
    touch_up(&e, 7, t + 60);
    m = read_tp_msg(&e, &ok2);
    CHECK(ok2 && m.type == TE_MSG_SLOT_UP && m.slot == bg_slot, "empty-area touch up -> worker touchpad");
    env_free(&e);
}

static void test_keyboard_combo(void)
{
    struct test_env e;
    env_init(&e, test_layout_json, 1000, 500, false);
    uint64_t t = 4000;
    int mark = e.out.nrec;
    /* k rect px x=100..200 y=50..100 */
    touch_down(&e, 0, 125, 75, 40, 1000, 500, t);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_SPACE, 1, mark) == 1, "keyboard space press");
    touch_up(&e, 0, t + 3);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_SPACE, 0, mark) == 1, "keyboard space release");

    /* combo rect px x=250..350 y=50..100, center (300,75) */
    mark = e.out.nrec;
    touch_down(&e, 1, 275, 75, 41, 1000, 500, 5000);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_LEFTCTRL, 1, mark) == 1, "combo first key press");
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_C, 1, mark) == 0, "combo second key not yet pressed");
    uint64_t next = t2k_input_tick(&e.in, 5010);
    CHECK(next == 5030, "combo next due 5030 got %llu", (unsigned long long)next);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_C, 1, mark) == 0, "combo second key waits for delay");
    next = t2k_input_tick(&e.in, 5030);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_C, 1, mark) == 1, "combo second key pressed at due");
    CHECK(next == 0, "combo no further due");
    touch_up(&e, 1, 5035);
    int ctrl0 = find_rec_index(&e.out, 0, EV_KEY, KEY_LEFTCTRL, 0, mark);
    int c0 = find_rec_index(&e.out, 0, EV_KEY, KEY_C, 0, mark);
    CHECK(c0 >= 0 && ctrl0 >= 0 && c0 < ctrl0, "combo releases in reverse order (C then Ctrl)");

    /* quick tap shorter than delay: only first key pressed and released */
    mark = e.out.nrec;
    touch_down(&e, 2, 275, 75, 42, 1000, 500, 6000);
    t2k_input_tick(&e.in, 6010);
    touch_up(&e, 2, 6015);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_LEFTCTRL, 1, mark) == 1 &&
          count_rec(&e.out, 0, EV_KEY, KEY_LEFTCTRL, 0, mark) == 1,
          "quick combo tap releases Ctrl");
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_C, 1, mark) == 0 &&
          count_rec(&e.out, 0, EV_KEY, KEY_C, 0, mark) == 0,
          "quick combo tap never presses C");
    env_free(&e);
}

static void test_multitouch_concurrent(void)
{
    struct test_env e;
    env_init(&e, test_layout_json, 1000, 500, false);
    uint64_t t = 7000;
    int mark = e.out.nrec;
    /* slot0 stick, slot1 A, slot2 touchpad, slot3 keyboard, slot4 mouse */
    touch_down(&e, 0, 95, 350, 50, 1000, 500, t);
    touch_move(&e, 0, 95 + 75, 350, 1000, 500, t + 1);
    touch_down(&e, 1, 850, 350, 51, 1000, 500, t + 2);
    touch_down(&e, 2, 410, 370, 52, 1000, 500, t + 3);
    touch_down(&e, 3, 125, 75, 53, 1000, 500, t + 4);
    touch_down(&e, 4, 625, 75, 54, 1000, 500, t + 5);
    /* all five simultaneous controls active */
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_X, mark) > 32000, "concurrent stick active");
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 1, mark) == 1, "concurrent A active");
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_SPACE, 1, mark) == 1, "concurrent keyboard active");
    CHECK(count_rec(&e.out, 2, EV_KEY, BTN_LEFT, 1, mark) == 1, "concurrent mouse button active");
    int tp_down = 0;
    bool ok = false;
    while (true) {
        struct te_msg m = read_tp_msg(&e, &ok);
        if (!ok) break;
        if (m.type == TE_MSG_SLOT_DOWN && m.slot == 2) tp_down++;
    }
    CHECK(tp_down == 1, "concurrent touchpad down routed");

    /* move stick while others held */
    touch_move(&e, 0, 95, 350 - 75, 1000, 500, t + 10);
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_X, mark) == 0 &&
          last_rec_value(&e.out, 1, EV_ABS, ABS_Y, mark) < -32000, "stick move independent");
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 0, mark) == 0 &&
          count_rec(&e.out, 0, EV_KEY, KEY_SPACE, 0, mark) == 0 &&
          count_rec(&e.out, 2, EV_KEY, BTN_LEFT, 0, mark) == 0, "other controls undisturbed");

    touch_up(&e, 1, t + 20);
    touch_up(&e, 3, t + 21);
    touch_up(&e, 4, t + 22);
    touch_up(&e, 2, t + 23);
    touch_up(&e, 0, t + 24);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 0, mark) == 1, "A released");
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_SPACE, 0, mark) == 1, "keyboard released");
    CHECK(count_rec(&e.out, 2, EV_KEY, BTN_LEFT, 0, mark) == 1, "mouse released");
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_X, mark) == 0 &&
          last_rec_value(&e.out, 1, EV_ABS, ABS_Y, mark) == 0, "stick neutral on up");
    ok = false;
    int tp_up = 0;
    while (true) {
        struct te_msg m = read_tp_msg(&e, &ok);
        if (!ok) break;
        if (m.type == TE_MSG_SLOT_UP && m.slot == 2) tp_up++;
    }
    CHECK(tp_up == 1, "touchpad up routed");
    env_free(&e);
}

static void test_layers_and_exit(void)
{
    struct test_env e;
    env_init(&e, test_layout_json, 1000, 500, false);
    int cur0 = e.state.current_layer[0];
    CHECK(cur0 == t2k_config_find_layer(&e.cfg.orientations[0], "main"), "initial layer main");
    int exit_before = e.exit_count;
    /* menu px x=800..900 y=50..100 center (850,75) */
    touch_down(&e, 0, 825, 75, 60, 1000, 500, 8000);
    CHECK(e.state.current_layer[0] == t2k_config_find_layer(&e.cfg.orientations[0], "gui"),
          "menu switches to gui layer");
    touch_up(&e, 0, 8005);
    /* gui exit px x=400..600 y=200..300 center (500,250) */
    touch_down(&e, 1, 450, 250, 61, 1000, 500, 8010);
    CHECK(e.exit_count == exit_before + 1, "exit button triggers request_exit");
    touch_up(&e, 1, 8015);
    /* resume px x=100..300 y=200..300 center (200,250) */
    touch_down(&e, 2, 150, 250, 62, 1000, 500, 8020);
    CHECK(e.state.current_layer[0] == t2k_config_find_layer(&e.cfg.orientations[0], "main"),
          "resume switches back to main");
    touch_up(&e, 2, 8025);
    /* when gui hidden, tapping its former exit area does nothing */
    int exit_mid = e.exit_count;
    touch_down(&e, 3, 450, 250, 63, 1000, 500, 8030);
    touch_up(&e, 3, 8035);
    CHECK(e.exit_count == exit_mid, "hidden gui layer controls not hittable");
    env_free(&e);
}

static void test_direct_and_resize(void)
{
    /* portrait orientation: compositor already provides oriented surface pixels */
    struct test_env e;
    env_init(&e, test_layout_json, 500, 1000, false);
    CHECK(e.state.orient_idx == 1, "portrait orientation index");
    int mark = e.out.nrec;
    uint64_t t = 9000;
    touch_down(&e, 0, 100, 150, 70, 500, 1000, t);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 1, mark) == 1, "portrait surface touch hits pbtn");
    touch_up(&e, 0, t + 5);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 0, mark) == 1, "portrait release");
    env_free(&e);

    /* resize cancels held controls and updates geometry */
    env_init(&e, test_layout_json, 1000, 500, false);
    mark = e.out.nrec;
    touch_down(&e, 0, 125, 75, 80, 1000, 500, t);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_SPACE, 1, mark) == 1, "pre-resize space press");
    t2k_state_set_screen(&e.state, &e.cfg, 800, 500);
    t2k_input_tick(&e.in, t + 10);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_SPACE, 0, mark) == 1, "resize cancels and releases space");
    touch_move(&e, 0, 126, 75, 800, 500, t + 20);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_SPACE, 1, mark) == 1, "canceled finger stays canceled after resize");
    touch_up(&e, 0, t + 25);
    int mark2 = e.out.nrec;
    touch_down(&e, 1, 680, 350, 81, 800, 500, t + 30);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 1, mark2) == 1, "new hit test after resize");
    touch_up(&e, 1, t + 35);
    env_free(&e);

    /* touchscreen mode: empty area does NOT route to worker touchpad */
    char err[256] = "";
    struct t2k_config cfgt;
    CHECK(t2k_config_parse(test_layout_json, &cfgt, err, sizeof(err)) == 0, "parse for touchscreen mode");
    cfgt.touch_mode = T2K_TOUCHSCREEN;
    struct t2k_state st;
    t2k_state_init(&st, &cfgt);
    t2k_state_set_screen(&st, &cfgt, 1000, 500);
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0, "socketpair mode");
    int fl = fcntl(sv[1], F_GETFL, 0);
    fcntl(sv[1], F_SETFL, fl | O_NONBLOCK);
    struct t2k_worker tw;
    memset(&tw, 0, sizeof(tw));
    tw.fd = sv[0];
    tw.pid = -1;
    struct t2k_outputs out;
    CHECK(t2k_outputs_open(&out, NULL, true, err, sizeof(err)) == 0, "outputs for touchscreen mode");
    struct t2k_input in;
    t2k_input_init(&in, &cfgt, &st, &out, &tw);
    t2k_input_tick(&in, t2k_mono_ms());
    t2k_input_touch_down(&in, 0, 500, 120);
    t2k_input_touch_frame(&in, 9200);
    struct te_msg tm;
    ssize_t rn = read(sv[1], &tm, sizeof(tm));
    CHECK(rn < 0 && errno == EAGAIN, "touchscreen mode: empty area not routed to worker");
    t2k_input_touch_up(&in, 0);
    t2k_input_touch_frame(&in, 9210);
    t2k_outputs_close(&out);
    close(sv[0]); close(sv[1]);
    t2k_state_destroy(&st);
    t2k_config_free(&cfgt);
}

static void test_output_trigger_hat_and_release_all(void)
{
    struct test_env e;
    /* add triggers/hat dirs via a small layout? Use release_all on active controls instead. */
    env_init(&e, test_layout_json, 1000, 500, false);
    uint64_t t = 10000;
    int mark = e.out.nrec;
    touch_down(&e, 0, 850, 350, 90, 1000, 500, t);       /* A */
    touch_down(&e, 1, 125, 75, 91, 1000, 500, t + 1);    /* space */
    touch_down(&e, 2, 625, 75, 92, 1000, 500, t + 2);    /* mouse left */
    touch_down(&e, 3, 95, 350, 93, 1000, 500, t + 3);    /* stick */
    touch_move(&e, 3, 95 + 75, 350, 1000, 500, t + 4);
    touch_down(&e, 4, 350, 300, 94, 1000, 500, t + 5);   /* dpad */
    touch_move(&e, 4, 390, 300, 1000, 500, t + 6);
    touch_down(&e, 5, 410, 370, 95, 1000, 500, t + 7);   /* touchpad */
    t2k_input_release_all(&e.in);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 0, mark) == 1, "release_all releases A");
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_SPACE, 0, mark) == 1, "release_all releases space");
    CHECK(count_rec(&e.out, 2, EV_KEY, BTN_LEFT, 0, mark) == 1, "release_all releases mouse");
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_X, mark) == 0, "release_all neutral stick X");
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_HAT0X, mark) == 0, "release_all neutral hat X");
    bool ok = false;
    int cancel = 0;
    while (true) {
        struct te_msg m = read_tp_msg(&e, &ok);
        if (!ok) break;
        if (m.type == TE_MSG_SLOT_CANCEL && m.slot == 5) cancel++;
    }
    CHECK(cancel == 1, "release_all sends touchpad cancel");
    CHECK(e.state.orients[0].ctls[0].active_count == 0 && e.state.orients[0].ctls[0].press_count == 0,
          "release_all resets visual state");
    /* release_all again should not emit duplicate releases */
    int mark3 = e.out.nrec;
    t2k_input_release_all(&e.in);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 0, mark3) == 0 &&
          count_rec(&e.out, 0, EV_KEY, KEY_SPACE, 0, mark3) == 0, "second release_all idempotent");

    /* trigger + hat direction single-direction bindings */
    const char *trig_layout =
        "{\"schema\":\"touch2key.layout\",\"version\":1,\"controllers\":["
        "{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"uinput\"}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\",\"visible_when\":\"always\",\"controls\":["
        "{\"id\":\"lt\",\"uuid\":\"u1\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},\"bind\":{\"device\":\"pad0\",\"semantic\":\"left_trigger\"}},"
        "{\"id\":\"dl\",\"uuid\":\"u2\",\"type\":\"dpad\",\"rect\":{\"x\":0.3,\"y\":0.1,\"w\":0.1,\"h\":0.1},\"bind\":{\"device\":\"pad0\",\"semantic\":\"dpad_left\"}}"
        "]}]}}}";
    env_free(&e);
    env_init(&e, trig_layout, 1000, 500, false);
    mark = e.out.nrec;
    touch_down(&e, 0, 125, 75, 100, 1000, 500, 11000);
    CHECK(count_rec(&e.out, 1, EV_ABS, ABS_Z, 255, mark) == 1, "trigger press 255");
    touch_up(&e, 0, 11005);
    CHECK(count_rec(&e.out, 1, EV_ABS, ABS_Z, 0, mark) == 1, "trigger release 0");
    touch_down(&e, 1, 325, 75, 101, 1000, 500, 11010);
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_HAT0X, mark) == -1, "dpad_left hat X=-1");
    touch_up(&e, 1, 11015);
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_HAT0X, mark) == 0, "dpad_left hat X=0 on release");
    env_free(&e);
}

static int rect_nonzero(uint32_t *px, int w, int h, double x0, double y0, double rw, double rh)
{
    int n = 0;
    int ix0 = (int)x0, ix1 = (int)(x0 + rw), iy0 = (int)y0, iy1 = (int)(y0 + rh);
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > w) ix1 = w;
    if (iy1 > h) iy1 = h;
    for (int y = iy0; y < iy1; y++)
        for (int x = ix0; x < ix1; x++)
            if ((px[y * w + x] >> 24) > 0) n++;
    return n;
}

static uint64_t rect_sig(uint32_t *px, int w, int h, double x0, double y0, double rw, double rh)
{
    uint64_t s = 0;
    int ix0 = (int)x0, ix1 = (int)(x0 + rw), iy0 = (int)y0, iy1 = (int)(y0 + rh);
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > w) ix1 = w;
    if (iy1 > h) iy1 = h;
    for (int y = iy0; y < iy1; y++)
        for (int x = ix0; x < ix1; x++)
            s = s * 1315423911u + px[y * w + x] + (uint64_t)(x * 31 + y);
    return s;
}

static void test_renderer(void)
{
    struct test_env e;
    env_init(&e, test_layout_json, 1000, 500, false);
    struct t2k_snap snap;
    t2k_state_snapshot(&e.state, &e.cfg, &snap);
    uint32_t *px = calloc((size_t)snap.w * snap.h, sizeof(uint32_t));
    CHECK(px != NULL, "render alloc");
    t2k_render_frame(&snap, px, snap.w, snap.h);
    /* background transparent at empty spot */
    CHECK((px[5 * snap.w + 5] >> 24) == 0, "overlay background transparent");
    /* A button (rect px 800..900 x 300..400) drawn as character glyph only */
    int a_pixels = rect_nonzero(px, snap.w, snap.h, 800, 300, 100, 100);
    CHECK(a_pixels > 50, "button A glyph drawn (%d px)", a_pixels);
    /* button background is transparent: corner far from glyph must be clear */
    CHECK((px[305 * snap.w + 805] >> 24) == 0, "button A has no background box");
    uint64_t a_before = rect_sig(px, snap.w, snap.h, 800, 300, 100, 100);
    /* joystick center (95,350) drawn as circle */
    CHECK(rect_nonzero(px, snap.w, snap.h, 20, 250, 150, 200) > 5000, "joystick circle drawn");
    /* gui layer controls hidden initially: resume rect x=100..200 y=200..300 clear */
    CHECK(rect_nonzero(px, snap.w, snap.h, 171, 200, 29, 100) == 0, "hidden gui layer not drawn");
    /* press A -> snapshot render changes pixels and shows pressed color */
    touch_down(&e, 0, 850, 350, 110, 1000, 500, 12000);
    t2k_state_snapshot(&e.state, &e.cfg, &snap);
    t2k_render_frame(&snap, px, snap.w, snap.h);
    uint64_t a_after = rect_sig(px, snap.w, snap.h, 800, 300, 100, 100);
    CHECK(a_after != a_before, "pressed button changes rendered glyph color");
    /* pressed feedback: glow panel lights up; idle corner was transparent */
    CHECK((px[320 * snap.w + 820] >> 24) > 10, "pressed button lights up glow background");
    touch_up(&e, 0, 12005);
    t2k_state_snapshot(&e.state, &e.cfg, &snap);
    t2k_render_frame(&snap, px, snap.w, snap.h);
    CHECK((px[320 * snap.w + 820] >> 24) == 0, "button glow disappears after release");
    /* switch gui layer -> resume glyph drawn */
    touch_down(&e, 1, 825, 75, 111, 1000, 500, 12010);
    touch_up(&e, 1, 12015);
    t2k_state_snapshot(&e.state, &e.cfg, &snap);
    t2k_render_frame(&snap, px, snap.w, snap.h);
    CHECK(rect_nonzero(px, snap.w, snap.h, 171, 200, 29, 100) > 10, "visible gui layer resume glyph drawn");
    free(px);
    env_free(&e);

    /* custom labels & PS/arrow glyphs render as plain text */
    const char *sym_layout =
        "{\"schema\":\"touch2key.layout\",\"version\":1,\"controllers\":["
        "{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"uinput\"}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\",\"visible_when\":\"always\",\"controls\":["
        "{\"id\":\"c\",\"uuid\":\"u1\",\"type\":\"button\",\"label\":\"○\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},\"bind\":{\"device\":\"pad0\",\"semantic\":\"south\"}},"
        "{\"id\":\"x\",\"uuid\":\"u2\",\"type\":\"button\",\"label\":\"×\",\"rect\":{\"x\":0.3,\"y\":0.1,\"w\":0.1,\"h\":0.1},\"bind\":{\"device\":\"pad0\",\"semantic\":\"east\"}},"
        "{\"id\":\"t\",\"uuid\":\"u3\",\"type\":\"button\",\"label\":\"△\",\"rect\":{\"x\":0.5,\"y\":0.1,\"w\":0.1,\"h\":0.1},\"bind\":{\"device\":\"pad0\",\"semantic\":\"west\"}},"
        "{\"id\":\"s\",\"uuid\":\"u4\",\"type\":\"button\",\"label\":\"□\",\"rect\":{\"x\":0.7,\"y\":0.1,\"w\":0.1,\"h\":0.1},\"bind\":{\"device\":\"pad0\",\"semantic\":\"north\"}},"
        "{\"id\":\"jump\",\"uuid\":\"u5\",\"type\":\"button\",\"label\":\"JUMP\",\"rect\":{\"x\":0.1,\"y\":0.4,\"w\":0.15,\"h\":0.1},\"bind\":{\"device\":\"pad0\",\"semantic\":\"start\"}},"
        "{\"id\":\"zh\",\"uuid\":\"u6\",\"type\":\"button\",\"label\":\"跳跃\",\"rect\":{\"x\":0.3,\"y\":0.4,\"w\":0.15,\"h\":0.1},\"bind\":{\"device\":\"pad0\",\"semantic\":\"back\"}}"
        "]}]}}}";
    char err[256] = "";
    struct t2k_config cfg2;
    CHECK(t2k_config_parse(sym_layout, &cfg2, err, sizeof(err)) == 0, "symbol layout parse: %s", err);
    struct t2k_state st2;
    t2k_state_init(&st2, &cfg2);
    t2k_state_set_screen(&st2, &cfg2, 1000, 500);
    t2k_state_snapshot(&st2, &cfg2, &snap);
    uint32_t *px2 = calloc((size_t)snap.w * snap.h, sizeof(uint32_t));
    t2k_render_frame(&snap, px2, snap.w, snap.h);
    CHECK(rect_nonzero(px2, snap.w, snap.h, 100, 50, 50, 50) > 20, "circle symbol rendered");
    CHECK(rect_nonzero(px2, snap.w, snap.h, 300, 50, 50, 50) > 20, "cross symbol rendered");
    CHECK(rect_nonzero(px2, snap.w, snap.h, 500, 50, 50, 50) > 20, "triangle symbol rendered");
    CHECK(rect_nonzero(px2, snap.w, snap.h, 700, 50, 50, 50) > 20, "square symbol rendered");
    CHECK(rect_nonzero(px2, snap.w, snap.h, 100, 200, 75, 50) > 20, "custom JUMP label rendered");
    CHECK(t2k_text_is_pango(), "Pango real-text renderer active");
    CHECK(rect_nonzero(px2, snap.w, snap.h, 300, 200, 75, 50) > 20, "Chinese label 跳跃 rendered");
    free(px2);
    t2k_state_destroy(&st2);
    t2k_config_free(&cfg2);
}

static void test_default_layout_render_sizes(void)
{
    char err[512] = "";
    struct t2k_config cfg;
    CHECK(t2k_config_load("layouts/default.json", &cfg, err, sizeof(err)) == 0, "load default: %s", err);
    int sizes[][2] = { { 1524, 1016 }, { 1280, 720 }, { 720, 1280 } };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        struct t2k_state st;
        t2k_state_init(&st, &cfg);
        t2k_state_set_screen(&st, &cfg, sizes[i][0], sizes[i][1]);
        struct t2k_snap snap;
        t2k_state_snapshot(&st, &cfg, &snap);
        uint32_t *px = calloc((size_t)snap.w * snap.h, sizeof(uint32_t));
        CHECK(px != NULL, "alloc default render");
        t2k_render_frame(&snap, px, snap.w, snap.h);
        int nonempty = 0, transparent = 0;
        for (int k = 0; k < snap.w * snap.h; k++) {
            if ((px[k] >> 24) > 0) nonempty++;
            else transparent++;
        }
        CHECK(nonempty > 1000 && transparent > 1000, "default layout %dx%d renders controls over transparent",
              sizes[i][0], sizes[i][1]);
        free(px);
        t2k_state_destroy(&st);
    }
    t2k_config_free(&cfg);
}

static void test_backend_selection(void)
{
    char reason[256] = "";
    struct t2k_probe_result pr;
    memset(&pr, 0, sizeof(pr));

    /* Hyprland/Sway-like native capabilities: layer-shell + wlr virtual pointer. */
    pr.layer_shell_available = true;
    pr.layer_shell_has_required = true;
    pr.virtual_pointer_available = true;
    pr.labwc_installed = true;
    CHECK(t2k_select_backend(T2K_BACKEND_AUTO, &pr, reason, sizeof(reason)) == T2K_BACKEND_NATIVE,
          "auto selects native when layer-shell and virtual pointer are available");
    CHECK(t2k_select_backend(T2K_BACKEND_NATIVE, &pr, reason, sizeof(reason)) == T2K_BACKEND_NATIVE,
          "explicit native accepted with virtual pointer");

    /* KWin-like: layer-shell exists but no zwlr_virtual_pointer_manager_v1. */
    pr.virtual_pointer_available = false;
    CHECK(t2k_select_backend(T2K_BACKEND_AUTO, &pr, reason, sizeof(reason)) == T2K_BACKEND_NESTED_LABWC,
          "auto falls back to nested_labwc without virtual pointer");
    CHECK(t2k_select_backend(T2K_BACKEND_NATIVE, &pr, reason, sizeof(reason)) == T2K_BACKEND_UNAVAILABLE,
          "explicit native rejected without virtual pointer");
    CHECK(strstr(reason, "zwlr_virtual_pointer_manager_v1") != NULL,
          "native rejection mentions missing virtual pointer: %s", reason);

    /* Same KWin-like case without labwc: explicit nested_gamescope still available. */
    pr.labwc_installed = false;
    pr.gamescope_installed = true;
    pr.gamescope_meets_min = true;
    strcpy(pr.gamescope_version, "3.17.2");
    CHECK(t2k_select_backend(T2K_BACKEND_AUTO, &pr, reason, sizeof(reason)) == T2K_BACKEND_NESTED_GAMESCOPE,
          "auto falls back to nested_gamescope when labwc missing");

    /* No fallback installed: unavailable with virtual pointer reason. */
    pr.gamescope_installed = false;
    CHECK(t2k_select_backend(T2K_BACKEND_AUTO, &pr, reason, sizeof(reason)) == T2K_BACKEND_UNAVAILABLE,
          "auto unavailable without usable fallback");
    CHECK(strstr(reason, "zwlr_virtual_pointer_manager_v1") != NULL,
          "auto failure reason mentions missing virtual pointer: %s", reason);

    /* GNOME-like: no layer-shell, labwc available. */
    memset(&pr, 0, sizeof(pr));
    pr.labwc_installed = true;
    CHECK(t2k_select_backend(T2K_BACKEND_AUTO, &pr, reason, sizeof(reason)) == T2K_BACKEND_NESTED_LABWC,
          "auto selects nested_labwc without layer-shell");
}

int main(void)
{
    test_json_parser();
    test_config_validation();
    test_button_refcount_and_slip();
    test_joystick_dpad();
    test_touchpad_mouse();
    test_keyboard_combo();
    test_multitouch_concurrent();
    test_layers_and_exit();
    test_direct_and_resize();
    test_output_trigger_hat_and_release_all();
    test_renderer();
    test_default_layout_render_sizes();
    test_backend_selection();
    if (g_failures) {
        fprintf(stderr, "RESULT: FAIL (%d/%d checks failed)\n", g_failures, g_checks);
        return 1;
    }
    printf("RESULT: PASS (%d checks)\n", g_checks);
    return 0;
}
