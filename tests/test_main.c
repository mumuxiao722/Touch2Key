/* touch2key unit/integration tests (no physical device required).
 * SPDX-License-Identifier: GPL-3.0-only
 */
#define _GNU_SOURCE
#include "config.h"
#include "t2k-config.h"
#ifdef T2K_HAVE_LIBINPUT
#include "blocked_touch.h"
#endif
#include "input.h"
#include "json.h"
#include "output.h"
#include "overlay.h"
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
#include <sys/stat.h>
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
"    {\"id\":\"rstick\",\"uuid\":\"u-rstick\",\"type\":\"joystick\",\"rect\":{\"x\":0.55,\"y\":0.5,\"w\":0.2,\"h\":0.2},\"bind\":{\"device\":\"pad0\",\"semantic\":\"right_stick\"},\"deadzone\":0.08},"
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
    v = json_parse("[\"跳跃·🎮\",\"\\u8df3\\u8dc3\\u00b7\\ud83c\\udfae\"]", err, sizeof(err));
    CHECK(v && !strcmp(v->u.array.items[0]->u.string, "跳跃·🎮") &&
          !strcmp(v->u.array.items[1]->u.string, "跳跃·🎮"), "literal and escaped UTF-8 match");
    json_free(v);
    const char *bad[] = {"\"\xe4\xb8", "\"\xc0\x80\"", "\"\xed\xa0\x80\"", "\"\\udfff\""};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        v = json_parse(bad[i], err, sizeof(err));
        CHECK(!v, "invalid UTF-8 string rejected");
        json_free(v);
    }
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

    const char *ps5_only =
        "{\"schema\":\"touch2key.layout\",\"version\":1,\"controllers\":["
        "{\"id\":\"pad0\",\"type\":\"ps5\",\"backend\":\"usbip\"}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\",\"visible_when\":\"always\",\"controls\":["
        "{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},\"bind\":{\"device\":\"pad0\",\"semantic\":\"south\"}}]}]}}}";
    CHECK(t2k_config_parse(ps5_only, &cfg, err, sizeof(err)) == 0,
          "accepts PS5 USBIP controller (%s)", err);
    CHECK(cfg.n_controllers == 1 && cfg.controllers[0].pad_index == 0 &&
          t2k_config_requires_usbip(&cfg) && t2k_config_pad_count(&cfg) == 1,
          "PS5 USBIP controller metadata");
    c = find_ctl(&cfg, 0, "main", "a");
    CHECK(c && c->action.pad_index == 0, "PS5 action pad_index resolved");
    t2k_config_free(&cfg);

    const char *ps4_uinput =
        "{\"schema\":\"touch2key.layout\",\"version\":1,\"controllers\":["
        "{\"id\":\"pad0\",\"type\":\"ps4\",\"backend\":\"uinput\"}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\",\"visible_when\":\"always\",\"controls\":[]}]}}}";
    CHECK(t2k_config_parse(ps4_uinput, &cfg, err, sizeof(err)) < 0 && strstr(err, "requires backend usbip") != NULL,
          "rejects PS4 uinput backend (%s)", err);

    const char *xbox_usbip =
        "{\"schema\":\"touch2key.layout\",\"version\":1,\"controllers\":["
        "{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"usbip\"}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\",\"visible_when\":\"always\",\"controls\":[]}]}}}";
    CHECK(t2k_config_parse(xbox_usbip, &cfg, err, sizeof(err)) == 0,
          "accepts Xbox USBIP controller (%s)", err);
    CHECK(t2k_config_requires_usbip(&cfg), "Xbox USBIP requires usbip capability");
    t2k_config_free(&cfg);

    const char *two_pads =
        "{\"schema\":\"touch2key.layout\",\"version\":1,\"controllers\":["
        "{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"uinput\"},"
        "{\"id\":\"pad1\",\"type\":\"xbox\",\"backend\":\"uinput\"}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\",\"visible_when\":\"always\",\"controls\":[]}]}}}";
    CHECK(t2k_config_parse(two_pads, &cfg, err, sizeof(err)) < 0 && strstr(err, "experimental") != NULL,
          "requires experimental flag for multi-gamepad (%s)", err);

    const char *two_pads_exp =
        "{\"schema\":\"touch2key.layout\",\"version\":1,\"controllers\":["
        "{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"uinput\",\"primary\":true},"
        "{\"id\":\"pad1\",\"type\":\"ps5\",\"backend\":\"usbip\",\"experimental\":true}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\",\"visible_when\":\"always\",\"controls\":["
        "{\"id\":\"stick\",\"uuid\":\"u1\",\"type\":\"joystick\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.2,\"h\":0.2},\"bind\":{\"device\":\"pad1\",\"semantic\":\"left_stick\"}},"
        "{\"id\":\"a\",\"uuid\":\"u2\",\"type\":\"button\",\"rect\":{\"x\":0.5,\"y\":0.1,\"w\":0.1,\"h\":0.1},\"bind\":{\"device\":\"pad0\",\"semantic\":\"south\"}}]}]}}}";
    CHECK(t2k_config_parse(two_pads_exp, &cfg, err, sizeof(err)) == 0,
          "accepts experimental multi-gamepad layout (%s)", err);
    CHECK(t2k_config_pad_count(&cfg) == 2 && cfg.controllers[1].pad_index == 1,
          "pad slots assigned");
    c = find_ctl(&cfg, 0, "main", "stick");
    CHECK(c && c->action.pad_index == 1 && c->action.controller_index == 1,
          "pad1 action resolves pad_index=1");
    CHECK(t2k_config_requires_usbip(&cfg), "multi-gamepad with PS5 requires USBIP");
    t2k_config_free(&cfg);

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
    CHECK(defcfg.touch_mode == T2K_TOUCHPAD && defcfg.n_controllers == 2 &&
          defcfg.gamepad_controller == -1 && defcfg.kbd_controller >= 0 &&
          defcfg.mouse_controller >= 0 && t2k_config_pad_count(&defcfg) == 0,
          "default layout is keyboard+mouse");
    CHECK(defcfg.n_orientations == 1 &&
          !strcmp(defcfg.orientations[0].name, "landscape") &&
          defcfg.orientations[0].n_layers == 1 &&
          defcfg.orientations[0].n_controls == 10,
          "default WASD layout shape");
    const struct t2k_control *wasd = find_ctl(&defcfg, 0, "main", "move");
    CHECK(wasd && wasd->action.kind == ACT_WASD, "default layout has WASD keyboard stick");
    CHECK(!defcfg.vibration, "keyboard+mouse default cannot enable vibration");
    CHECK(!find_ctl(&defcfg, 0, "main", "interact"), "default layout has no Minecraft-only E key");
    const struct t2k_control *pri = find_ctl(&defcfg, 0, "main", "mouse_primary");
    CHECK(pri && pri->follow_mouse && t2k_control_visible(pri, false) &&
          t2k_control_visible(pri, true), "primary button follows the finger in both scenes");
    const struct t2k_control *sec = find_ctl(&defcfg, 0, "main", "mouse_secondary");
    /* Coordinates use short-edge sizing; default layout targets a 3:2 screen. */
    CHECK(sec && pri && pri->has_corners && pri->corners == 9 &&
          sec->has_corners && sec->corners == 6 &&
          fabs((pri->rect.x + pri->rect.w * 2.0 / 3.0) - sec->rect.x) < 1e-6 &&
          sec->rect.y == pri->rect.y && sec->rect.h == pri->rect.h,
          "PRI/SEC form a joined left/right half-rounded button pair");
    const struct t2k_control *gui = find_ctl(&defcfg, 0, "main", "gui");
    CHECK(gui && !strcmp(gui->action_name, "toggle_gui") &&
          !strcmp(gui->label, "GUI") && gui->has_corners && gui->corners == 15 &&
          !gui->draggable && gui->rect.w > gui->rect.h &&
          gui->rect.x > 0.85f && gui->rect.y < 0.05f &&
          gui->rect.x + gui->rect.w * 2.0 / 3.0 <= 0.995,
          "default layout has top-right rectangular fixed GUI key");
    const struct t2k_control *esc = find_ctl(&defcfg, 0, "main", "escape");
    CHECK(esc && esc->action.kind == ACT_KEY && !strcmp(esc->semantic, "escape") &&
          t2k_control_visible(esc, false) && t2k_control_visible(esc, true),
          "WASD can open and dismiss the game menu with Escape");
    const struct t2k_control *tab = find_ctl(&defcfg, 0, "main", "tab");
    const struct t2k_control *ctrl_c = find_ctl(&defcfg, 0, "main", "ctrl_c");
    CHECK(tab && ctrl_c && esc->has_corners && esc->corners == 9 &&
          tab->has_corners && tab->corners == 0 &&
          ctrl_c->has_corners && ctrl_c->corners == 6 &&
          fabs((esc->rect.x + esc->rect.w * 2.0 / 3.0) - tab->rect.x) < 1e-6 &&
          fabs((tab->rect.x + tab->rect.w * 2.0 / 3.0) - ctrl_c->rect.x) < 1e-6 &&
          esc->rect.y == tab->rect.y && tab->rect.y == ctrl_c->rect.y,
          "ESC/TAB/CTRL+C form a joined segmented top row");
    t2k_config_free(&defcfg);

    CHECK(t2k_config_load("layouts/xbox-uinput.json", &defcfg, err, sizeof(err)) == 0,
          "Xbox uinput template validates: %s", err);
    CHECK(defcfg.touch_mode == T2K_TOUCHSCREEN_BLOCKED && defcfg.n_controllers == 1,
          "pad template starts in buttons-only mode with one gamepad");
    CHECK(!defcfg.vibration, "Xbox uinput template cannot enable vibration");
    for (int oi = 0; oi < 2; ++oi) {
        CHECK(!find_ctl(&defcfg, oi, "main", "menu"), "no layout-owned menu in orientation %d", oi);
        CHECK(defcfg.orientations[oi].n_layers == 1, "pad template needs no manual layer");
        CHECK(defcfg.orientations[oi].n_controls == 17 &&
              find_ctl(&defcfg, oi, "main", "l3") && find_ctl(&defcfg, oi, "main", "r3"),
              "full gamepad in orientation %d", oi);
        const struct t2k_control *fixed_gui = find_ctl(&defcfg, oi, "main", "gui");
        CHECK(fixed_gui && !strcmp(fixed_gui->action_name, "toggle_gui") &&
              fixed_gui->has_corners && fixed_gui->corners == 15 &&
              !strcmp(fixed_gui->label, "GUI"),
              "fixed GUI key in orientation %d", oi);
    }
    const struct t2k_control *start = find_ctl(&defcfg, 0, "main", "start");
    CHECK(start && !strcmp(start->label, "Menu") && !strcmp(start->semantic, "start"),
          "Xbox Menu is distinct from the quick menu");
    const struct t2k_control *rm = find_ctl(&defcfg, 0, "main", "rmove");
    CHECK(rm && rm->type == CTL_JOYSTICK && rm->action.kind == ACT_JOYSTICK &&
          rm->action.joy_axis_x == ABS_RX && rm->action.joy_axis_y == ABS_RY,
          "Xbox uinput landscape includes right stick on RX/RY");
    t2k_config_free(&defcfg);

    const char *usbip_layouts[] = {
        "layouts/ps4.json", "layouts/ps5.json", "layouts/switch.json", "layouts/xbox-usbip.json"
    };
    for (size_t i = 0; i < sizeof(usbip_layouts) / sizeof(usbip_layouts[0]); i++) {
        CHECK(t2k_config_load(usbip_layouts[i], &defcfg, err, sizeof(err)) == 0,
              "%s validates: %s", usbip_layouts[i], err);
        CHECK(defcfg.vibration, "%s allows vibration", usbip_layouts[i]);
        const struct t2k_control *pad_gui = find_ctl(&defcfg, 0, "main", "gui");
        CHECK(pad_gui && pad_gui->rect.x > 0.85f && pad_gui->rect.y < 0.05f &&
              pad_gui->rect.x + pad_gui->rect.w * 2.0 / 3.0 <= 0.995,
              "%s has top-right GUI fixed key", usbip_layouts[i]);
        t2k_config_free(&defcfg);
    }
    CHECK(t2k_config_load("layouts/switch.json", &defcfg, err, sizeof(err)) == 0,
          "Switch Pro template validates: %s", err);
    for (int oi = 0; oi < 2; ++oi) {
        const struct t2k_control *cap = find_ctl(&defcfg, oi, "main", "capture");
        CHECK(cap && !strcmp(cap->semantic, "capture") && !strcmp(cap->label, "Capture"),
              "Switch Pro Capture key in orientation %d maps to MISC1", oi);
    }
    t2k_config_free(&defcfg);
    const char *ps_layouts[] = { "layouts/ps4.json", "layouts/ps5.json" };
    for (size_t i = 0; i < sizeof(ps_layouts) / sizeof(ps_layouts[0]); i++) {
        CHECK(t2k_config_load(ps_layouts[i], &defcfg, err, sizeof(err)) == 0,
              "%s validates: %s", ps_layouts[i], err);
        for (int oi = 0; oi < 2; ++oi) {
            const struct t2k_control *lm = find_ctl(&defcfg, oi, "main", "move");
            const struct t2k_control *rm = find_ctl(&defcfg, oi, "main", "rmove");
            CHECK(lm && rm && lm->rect.y == rm->rect.y &&
                  lm->rect.w == rm->rect.w && lm->rect.h == rm->rect.h &&
                  rm->rect.x - lm->rect.x > 0.2f,
                  "%s orientation %d has parallel left/right sticks",
                  ps_layouts[i], oi);
        }
        t2k_config_free(&defcfg);
    }
    const char *vib_uinput =
        "{\"schema\":\"touch2key.layout\",\"version\":1,\"vibration\":true,\"controllers\":["
        "{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"uinput\"}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\","
        "\"visible_when\":\"always\",\"controls\":[]}]}}}";
    CHECK(t2k_config_parse(vib_uinput, &defcfg, err, sizeof(err)) == 0,
          "uinput vibration request parses: %s", err);
    CHECK(!defcfg.vibration, "Xbox uinput vibration request is forced off");
    t2k_config_free(&defcfg);
    const char *vib_bad =
        "{\"schema\":\"touch2key.layout\",\"version\":1,\"vibration\":\"yes\",\"controllers\":["
        "{\"id\":\"pad0\",\"type\":\"ps4\",\"backend\":\"usbip\"}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\","
        "\"visible_when\":\"always\",\"controls\":[]}]}}}";
    CHECK(t2k_config_parse(vib_bad, &defcfg, err, sizeof(err)) < 0,
          "rejects non-boolean vibration setting");

    const char *legacy_menu =
        "{\"version\":1,\"controllers\":[],\"orientations\":{\"landscape\":{\"layers\":["
        "{\"id\":\"main\",\"uuid\":\"m\",\"controls\":["
        "{\"id\":\"copy\",\"uuid\":\"custom\",\"type\":\"layer_switch_button\",\"target_layer\":\"gui\","
        "\"label\":\"菜单\",\"rect\":{\"x\":0.1,\"y\":0.2,\"w\":0.1,\"h\":0.1}}]},"
        "{\"id\":\"gui\",\"uuid\":\"t2k-lgui\",\"visible_when\":\"layer_active:gui\",\"controls\":["
        "{\"id\":\"resume\",\"uuid\":\"t2k-resume\",\"type\":\"layer_switch_button\",\"target_layer\":\"main\","
        "\"rect\":{\"x\":0.2,\"y\":0.2,\"w\":0.1,\"h\":0.1}},"
        "{\"id\":\"exit\",\"uuid\":\"t2k-exit\",\"type\":\"button\",\"action\":\"exit_session\","
        "\"rect\":{\"x\":0.3,\"y\":0.2,\"w\":0.1,\"h\":0.1}},"
        "{\"id\":\"custom\",\"uuid\":\"custom-exit\",\"type\":\"button\",\"action\":\"exit_session\","
        "\"rect\":{\"x\":0.5,\"y\":0.2,\"w\":0.1,\"h\":0.1}}]}]}}}";
    CHECK(t2k_config_parse(legacy_menu, &defcfg, err, sizeof(err)) == 0, "legacy menu: %s", err);
    const struct t2k_control *menu = find_ctl(&defcfg, 0, "main", "copy");
    CHECK(!menu, "legacy copied menu replaced by a session icon");
    c = find_ctl(&defcfg, 0, "gui", "custom");
    CHECK(defcfg.orientations[0].n_controls == 1 && c && c->local_index == 0 &&
          c->visibility == T2K_GUI_ONLY && !strcmp(c->action_name, "exit_session"),
          "remove old stock shortcuts only and reindex the remaining GUI controls");
    t2k_config_free(&defcfg);
}

static void test_semantics_and_multipad_outputs(void)
{
    char err[512] = "";
    struct t2k_config cfg;
    const char *layout =
        "{\"schema\":\"touch2key.layout\",\"version\":1,\"controllers\":["
        "{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"uinput\",\"primary\":true},"
        "{\"id\":\"pad1\",\"type\":\"ps5\",\"backend\":\"usbip\",\"experimental\":true}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\",\"visible_when\":\"always\",\"controls\":["
        "{\"id\":\"a\",\"uuid\":\"u1\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},\"bind\":{\"device\":\"pad0\",\"semantic\":\"south\"}},"
        "{\"id\":\"tp\",\"uuid\":\"u2\",\"type\":\"button\",\"rect\":{\"x\":0.3,\"y\":0.1,\"w\":0.1,\"h\":0.1},\"bind\":{\"device\":\"pad1\",\"semantic\":\"touchpad_click\"}},"
        "{\"id\":\"mic\",\"uuid\":\"u3\",\"type\":\"button\",\"rect\":{\"x\":0.5,\"y\":0.1,\"w\":0.1,\"h\":0.1},\"bind\":{\"device\":\"pad1\",\"semantic\":\"mic_mute\"}}]}]}}}";
    CHECK(t2k_config_parse(layout, &cfg, err, sizeof(err)) == 0, "multi-pad layout parse: %s", err);
    const struct t2k_control *c = find_ctl(&cfg, 0, "main", "tp");
    CHECK(c && c->action.kind == ACT_PAD_KEY && c->action.key_code == BTN_TOUCH &&
          c->action.pad_index == 1, "touchpad_click semantic resolved to pad1");
    c = find_ctl(&cfg, 0, "main", "mic");
    CHECK(c && c->action.kind == ACT_PAD_KEY && c->action.key_code == KEY_MICMUTE,
          "mic_mute semantic resolved");

    struct t2k_outputs out;
    CHECK(t2k_outputs_open_cfg(&out, &cfg, NULL, true, err, sizeof(err)) == 0,
          "multi-pad record outputs open: %s", err);
    CHECK(out.n_pads == 2 && out.pads[1].backend == T2K_PAD_BACKEND_USBIP &&
          strcmp(out.pads[1].type, "ps5") == 0, "record outputs configure pad1 as PS5 USBIP");
    const struct t2k_control *a = find_ctl(&cfg, 0, "main", "a");
    const struct t2k_control *tp = find_ctl(&cfg, 0, "main", "tp");
    t2k_outputs_acquire(&out, &a->action);
    t2k_outputs_acquire(&out, &tp->action);
    CHECK(count_rec(&out, 1, EV_KEY, BTN_SOUTH, 1, 0) == 1, "pad0 record uses dev=1");
    CHECK(count_rec(&out, 3, EV_KEY, BTN_TOUCH, 1, 0) == 1, "pad1 record uses dev=3");
    t2k_outputs_release(&out, &a->action);
    t2k_outputs_release(&out, &tp->action);
    CHECK(count_rec(&out, 1, EV_KEY, BTN_SOUTH, 0, 0) == 1, "pad0 release recorded");
    CHECK(count_rec(&out, 3, EV_KEY, BTN_TOUCH, 0, 0) == 1, "pad1 release recorded");
    CHECK(t2k_outputs_healthy(&out), "record outputs healthy");
    t2k_outputs_close(&out);
    t2k_config_free(&cfg);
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
    t2k_input_tick(&e.in, t + 30);
    t2k_input_tick(&e.in, t + 30 + 40);
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_X, mark) != 0 &&
          last_rec_value(&e.out, 1, EV_ABS, ABS_Y, mark) != 0,
          "stick release eases through intermediate value");
    t2k_input_tick(&e.in, t + 30 + 200);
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

static void test_touchscreen_blocked_mode(void)
{
    enum t2k_touch_mode m = T2K_TOUCHPAD;
    CHECK(t2k_parse_touch_mode("touchscreen_blocked", &m) == 0 &&
          m == T2K_TOUCHSCREEN_BLOCKED, "parse touchscreen_blocked token");
    CHECK(strcmp(t2k_touch_mode_name(T2K_TOUCHSCREEN_BLOCKED), "touchscreen_blocked") == 0,
          "touchscreen_blocked mode name round-trips");
    CHECK(t2k_parse_touch_mode("bogus", &m) < 0, "reject unknown touch mode");

    char err[256] = "";
    struct t2k_config bcfg;
    const char *blocked_json =
        "{\"schema\":\"touch2key.layout\",\"version\":1,\"touch_mode\":\"touchscreen_blocked\","
        "\"controllers\":[{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"uinput\"}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\",\"visible_when\":\"always\",\"controls\":[]}]}}}";
    CHECK(t2k_config_parse(blocked_json, &bcfg, err, sizeof(err)) == 0 &&
          bcfg.touch_mode == T2K_TOUCHSCREEN_BLOCKED,
          "layout parses touch_mode=touchscreen_blocked (%s)", err);
    t2k_config_free(&bcfg);

    struct test_env e;
    env_init(&e, test_layout_json, 1000, 500, false);
    e.cfg.touch_mode = T2K_TOUCHSCREEN_BLOCKED;
    uint64_t t = 12000;
    bool ok = false;
    struct t2k_snap snap;
    t2k_state_snapshot(&e.state, &e.cfg, &snap);
    const struct t2k_control *menu = t2k_input_control_at(&e.in, 500, 22);
    CHECK(menu && menu == snap.menu.cfg && menu->draggable && !strcmp(menu->action_name, "open_menu"),
          "session icon is centered above the controls without a layout entry");
    CHECK(!t2k_input_control_at(&e.in, 500, 44), "touches below the icon remain outside");
    t2k_input_set_camera(&e.in, true);
    CHECK(t2k_input_control_at(&e.in, 500, 22) == menu, "menu also works in camera");
    t2k_input_set_camera(&e.in, false);
    /* Empty area is swallowed: no touchpad worker routing. */
    touch_down(&e, 0, 500, 120, 100, 1000, 500, t);
    struct te_msg msg = read_tp_msg(&e, &ok);
    CHECK(!ok, "touchscreen_blocked: empty-area touch down not routed to touchpad");
    touch_move(&e, 0, 560, 150, 1000, 500, t + 2);
    msg = read_tp_msg(&e, &ok);
    CHECK(!ok, "touchscreen_blocked: empty-area touch move not routed to touchpad");
    touch_up(&e, 0, t + 3);
    msg = read_tp_msg(&e, &ok);
    CHECK(!ok, "touchscreen_blocked: empty-area touch up sends nothing");

    /* A dedicated PAD is a control even when the surrounding area is blocked. */
    touch_down(&e, 9, 410, 370, 104, 1000, 500, t + 4);
    msg = read_tp_msg(&e, &ok);
    CHECK(ok && msg.type == TE_MSG_SLOT_DOWN, "mode 3: dedicated PAD down");
    int pad_slot = msg.slot;
    touch_move(&e, 9, 430, 375, 1000, 500, t + 6);
    msg = read_tp_msg(&e, &ok);
    CHECK(ok && msg.type == TE_MSG_SLOT_MOVE && msg.slot == pad_slot, "mode 3: dedicated PAD motion");
    touch_up(&e, 9, t + 7);
    msg = read_tp_msg(&e, &ok);
    CHECK(ok && msg.type == TE_MSG_SLOT_UP && msg.slot == pad_slot, "mode 3: dedicated PAD up");

    /* Controls still work normally. */
    int mark = e.out.nrec;
    touch_down(&e, 1, 850, 350, 101, 1000, 500, t + 10);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 1, mark) == 1,
          "touchscreen_blocked: A button still active");
    touch_up(&e, 1, t + 12);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 0, mark) == 1,
          "touchscreen_blocked: A button release still active");

    mark = e.out.nrec;
    touch_down(&e, 2, 95, 350, 102, 1000, 500, t + 20);
    touch_move(&e, 2, 95 + 60, 350, 1000, 500, t + 21);
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_X, mark) > 10000,
          "touchscreen_blocked: left stick still works");
    touch_up(&e, 2, t + 23);
    t2k_input_tick(&e.in, t + 23);
    t2k_input_tick(&e.in, t + 23 + 200);
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_X, mark) == 0,
          "touchscreen_blocked: left stick release centres");

    mark = e.out.nrec;
    touch_down(&e, 3, 600, 300, 103, 1000, 500, t + 30); /* right stick center */
    touch_move(&e, 3, 600 - 40, 300 - 20, 1000, 500, t + 31);
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_RX, mark) < -10000 &&
          last_rec_value(&e.out, 1, EV_ABS, ABS_RY, mark) < -10000,
          "touchscreen_blocked: right stick still works");
    touch_up(&e, 3, t + 33);
    t2k_input_tick(&e.in, t + 33);
    t2k_input_tick(&e.in, t + 33 + 200);
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_RX, mark) == 0 &&
          last_rec_value(&e.out, 1, EV_ABS, ABS_RY, mark) == 0,
          "touchscreen_blocked: right stick release centres");

    mark = e.out.nrec;
    touch_down(&e, 1, 850, 350, 110, 1000, 500, t + 300);
    touch_down(&e, 2, 95, 350, 111, 1000, 500, t + 301);
    touch_move(&e, 2, 155, 350, 1000, 500, t + 302);
    t2k_input_toggle_controls(&e.in);
    t2k_state_snapshot(&e.state, &e.cfg, &snap);
    CHECK(snap.controls_hidden && !snap.n_controls && snap.menu.cfg,
          "hidden layout leaves just the session menu icon when no fixed GUI key exists");
    CHECK(t2k_input_control_at(&e.in, 500, 22) == snap.menu.cfg &&
          !t2k_input_control_at(&e.in, 850, 350), "menu remains hit while hidden");
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 0, mark) == 1 &&
          last_rec_value(&e.out, 1, EV_ABS, ABS_X, mark) == 0,
          "hide releases button and recenters stick");
    touch_up(&e, 1, t + 303);
    touch_up(&e, 2, t + 304);
    touch_down(&e, 3, 850, 350, 112, 1000, 500, t + 310);
    touch_up(&e, 3, t + 311);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 1, mark) == 1, "hidden button stays inert");
    t2k_input_toggle_controls(&e.in);
    CHECK(t2k_input_control_at(&e.in, 850, 350), "visibility toggle restores buttons");
    t2k_state_move_menu(&e.state, 1, 1);
    t2k_state_set_screen(&e.state, &e.cfg, 500, 1000);
    t2k_state_snapshot(&e.state, &e.cfg, &snap);
    CHECK(snap.menu.rx >= 0 && snap.menu.ry >= 0 &&
          snap.menu.rx + snap.menu.rw <= 500.001 &&
          snap.menu.ry + snap.menu.rh <= 1000.001,
          "dragged menu remains on screen after rotation");
    env_free(&e);
}

static void test_fixed_gui_key(void)
{
    char err[512] = "";
    struct t2k_config cfg;
    const char *layout =
        "{\"schema\":\"touch2key.layout\",\"version\":1,\"controllers\":[],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\","
        "\"visible_when\":\"always\",\"controls\":["
        "{\"id\":\"gui\",\"uuid\":\"u-gui\",\"type\":\"button\",\"label\":\"GUI\","
        "\"rect\":{\"x\":0.9,\"y\":0.02,\"w\":0.064,\"h\":0.064},"
        "\"action\":\"toggle_gui\",\"corners\":9,\"draggable\":true,\"visible_when\":\"always\"}]}]}}}";
    CHECK(t2k_config_parse(layout, &cfg, err, sizeof(err)) == 0, "fixed GUI layout parses: %s", err);
    const struct t2k_control *gui = find_ctl(&cfg, 0, "main", "gui");
    CHECK(gui && !strcmp(gui->action_name, "toggle_gui") && gui->has_corners &&
          gui->corners == 15 && !gui->draggable && !strcmp(gui->label, "GUI"),
          "fixed GUI key forces four rounded corners and non-draggable");
    t2k_config_free(&cfg);
    struct test_env e;
    env_init(&e, layout, 1000, 500, false);
    gui = find_ctl(&e.cfg, 0, "main", "gui");
    struct t2k_snap snap;
    t2k_state_snapshot(&e.state, &e.cfg, &snap);
    CHECK(snap.n_controls == 1 && snap.ctls[0].cfg == gui, "fixed GUI key is drawn");
    t2k_input_toggle_controls(&e.in);
    t2k_state_snapshot(&e.state, &e.cfg, &snap);
    CHECK(snap.controls_hidden && snap.n_controls == 1 && snap.ctls[0].cfg == gui &&
          t2k_input_control_at(&e.in, 910, 20) == gui,
          "fixed GUI key stays visible and hittable while controls are hidden");
    t2k_input_toggle_controls(&e.in);
    t2k_state_snapshot(&e.state, &e.cfg, &snap);
    CHECK(!snap.controls_hidden && snap.n_controls == 1, "fixed GUI key restores controls");
    t2k_state_move_menu(&e.state, 0.2, 0.8);
    t2k_state_snapshot(&e.state, &e.cfg, &snap);
    CHECK(fabs(snap.menu.rx - 200.0) < 0.1 && fabs(snap.menu.ry - 400.0) < 0.1 &&
          fabs(snap.ctls[0].rx - gui->rect.x * 1000.0) < 0.01,
          "menu and fixed GUI key have independent positions");
    env_free(&e);
}

static void test_keyboard_combo(void)
{
    struct test_env e;
    env_init(&e, test_layout_json, 1000, 500, false);
    uint64_t t = 4000;
    int mark = e.out.nrec;
    CHECK(!t2k_input_send_keys(&e.in, "exit_session", 100), "menu only accepts keys");
    CHECK(!t2k_input_send_keys(&e.in, "combo:c+c", 100), "reject duplicate keys");
    CHECK(t2k_input_send_keys(&e.in, "escape", 100), "menu single");
    CHECK(t2k_input_tick(&e.in, 110) == 135, "menu release deadline");
    t2k_input_tick(&e.in, 135);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_ESC, 1, mark) == 1 &&
          count_rec(&e.out, 0, EV_KEY, KEY_ESC, 0, mark) == 1, "menu single tap once");
    CHECK(t2k_input_send_keys(&e.in, "combo:left_ctrl+c", 200), "send menu combo");
    CHECK(t2k_input_tick(&e.in, 220) == 230, "menu uses layout combo delay");
    CHECK(t2k_input_tick(&e.in, 230) == 265, "menu chord held after final press");
    t2k_input_tick(&e.in, 265);
    int up = find_rec_index(&e.out, 0, EV_KEY, KEY_C, 0, mark);
    CHECK(up >= 0 && find_rec_index(&e.out, 0, EV_KEY, KEY_LEFTCTRL, 0, mark) > up,
          "menu reverse release");
    mark = e.out.nrec;
    CHECK(t2k_input_send_keys(&e.in, "mouse:left_button", 600), "menu mouse button");
    CHECK(count_rec(&e.out, 2, EV_KEY, BTN_LEFT, 1, mark) == 1, "menu mouse press");
    CHECK(t2k_input_tick(&e.in, 610) == 635, "menu mouse release deadline");
    t2k_input_tick(&e.in, 635);
    CHECK(count_rec(&e.out, 2, EV_KEY, BTN_LEFT, 0, mark) == 1, "menu mouse release");
    mark = e.out.nrec;
    CHECK(t2k_input_send_keys(&e.in, "combo:left_alt+tab", 300), "menu cancel setup");
    t2k_input_release_controls(&e.in);
    t2k_input_tick(&e.in, 500);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_LEFTALT, 0, mark) == 1 &&
          count_rec(&e.out, 0, EV_KEY, KEY_TAB, 1, mark) == 0, "cancel on focus loss");
    mark = e.out.nrec;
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
    touch_down(&e, 0, 95, 350, 48, 1000, 500, t - 500);
    touch_down(&e, 1, 600, 300, 49, 1000, 500, t - 499);
    touch_move(&e, 0, 170, 350, 1000, 500, t - 498);
    touch_move(&e, 1, 600, 250, 1000, 500, t - 497);
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_X, mark) > 32000 &&
          last_rec_value(&e.out, 1, EV_ABS, ABS_RY, mark) < -32000,
          "both sticks move independently");
    mark = e.out.nrec;
    touch_up(&e, 0, t - 496);
    t2k_input_tick(&e.in, t - 495);
    t2k_input_tick(&e.in, t - 310);
    CHECK(rec_axis(&e.out, 1, EV_ABS, ABS_RY, mark) == 0, "left release preserves right");
    touch_up(&e, 1, t - 300);
    t2k_input_tick(&e.in, t - 299);
    t2k_input_tick(&e.in, t - 100);
    mark = e.out.nrec;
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
    CHECK(tp_down == 1, "concurrent stick allows touchpad down");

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
    t2k_input_tick(&e.in, t + 24);
    t2k_input_tick(&e.in, t + 24 + 200);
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
    CHECK(tp_up == 1, "concurrent touchpad sends slot up");
    env_free(&e);
}

static void test_touchpad_with_sticks(void)
{
    struct test_env e;
    env_init(&e, test_layout_json, 1000, 500, false);
    uint64_t t = 9000;
    bool ok = false;
    struct te_msg m;

    /* Baseline: empty-area touchpad slide works without a stick held. */
    touch_down(&e, 7, 500, 120, 70, 1000, 500, t);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_DOWN, "baseline bg touchpad down routed");
    int bg = m.slot;
    touch_move(&e, 7, 540, 140, 1000, 500, t + 2);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_MOVE && m.slot == bg, "baseline bg touchpad move routed");
    touch_up(&e, 7, t + 3);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_UP && m.slot == bg, "baseline bg touchpad up routed");

    /* Active slide keeps working when left stick goes down. */
    touch_down(&e, 7, 500, 120, 71, 1000, 500, t + 4);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_DOWN, "second baseline bg down routed");
    bg = m.slot;
    touch_down(&e, 0, 95, 350, 72, 1000, 500, t + 6); /* left stick */
    m = read_tp_msg(&e, &ok);
    CHECK(!ok, "left stick down does not cancel active bg touchpad slide");
    touch_move(&e, 7, 580, 150, 1000, 500, t + 8);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_MOVE && m.slot == bg,
          "left stick active allows existing bg touchpad move");
    touch_up(&e, 7, t + 9);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_UP && m.slot == bg,
          "left stick active allows bg touchpad up");

    /* New empty-area touch while stick held also works. */
    touch_down(&e, 8, 500, 120, 73, 1000, 500, t + 10);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_DOWN, "left stick active allows new bg touchpad down");
    bg = m.slot;
    touch_move(&e, 8, 560, 150, 1000, 500, t + 12);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_MOVE && m.slot == bg, "left stick active allows new bg touchpad move");
    touch_up(&e, 8, t + 13);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_UP && m.slot == bg, "left stick active allows new bg touchpad up");

    /* Dedicated touchpad control also works while stick held. */
    touch_down(&e, 9, 410, 370, 74, 1000, 500, t + 14);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_DOWN, "left stick active allows dedicated touchpad down");
    bg = m.slot;
    touch_up(&e, 9, t + 15);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_UP && m.slot == bg, "left stick active allows dedicated touchpad up");

    /* Releasing the stick keeps touchpad sliding working. */
    touch_up(&e, 0, t + 16);
    touch_down(&e, 8, 500, 120, 75, 1000, 500, t + 18);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_DOWN, "bg touchpad works after left stick release");
    bg = m.slot;
    touch_move(&e, 8, 550, 145, 1000, 500, t + 20);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_MOVE && m.slot == bg, "bg touchpad move works after left stick release");
    touch_up(&e, 8, t + 21);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_UP && m.slot == bg, "bg touchpad up works after left stick release");

    /* Right stick also coexists with touchpad sliding. */
    touch_down(&e, 1, 600, 300, 76, 1000, 500, t + 24); /* right stick */
    touch_down(&e, 2, 500, 120, 77, 1000, 500, t + 26);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_DOWN, "right stick active allows bg touchpad down");
    bg = m.slot;
    touch_move(&e, 2, 560, 150, 1000, 500, t + 28);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_MOVE && m.slot == bg, "right stick active allows bg touchpad move");
    touch_up(&e, 2, t + 29);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_UP && m.slot == bg, "right stick active allows bg touchpad up");
    touch_up(&e, 1, t + 30);

    /* D-pad is not a left/right stick: it must not suppress touchpad slide. */
    touch_down(&e, 3, 350, 300, 78, 1000, 500, t + 32); /* dpad center */
    touch_down(&e, 4, 500, 120, 79, 1000, 500, t + 34);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_DOWN, "dpad active does not suppress touchpad down");
    bg = m.slot;
    touch_move(&e, 4, 550, 145, 1000, 500, t + 36);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_MOVE && m.slot == bg, "dpad active does not suppress touchpad move");
    touch_up(&e, 4, t + 37);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_UP && m.slot == bg, "dpad active touchpad up routed");
    touch_up(&e, 3, t + 38);

    /* Face buttons must not suppress touchpad slide either. */
    touch_down(&e, 5, 850, 350, 80, 1000, 500, t + 40); /* A button */
    touch_down(&e, 6, 500, 120, 81, 1000, 500, t + 42);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_DOWN, "face button active does not suppress touchpad down");
    bg = m.slot;
    touch_move(&e, 6, 550, 145, 1000, 500, t + 44);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_MOVE && m.slot == bg, "face button active does not suppress touchpad move");
    touch_up(&e, 6, t + 45);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_UP && m.slot == bg, "face button active touchpad up routed");
    touch_up(&e, 5, t + 46);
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
    touch_down(&e, 4, 350, 300, 94, 1000, 500, t + 5);   /* dpad */
    touch_move(&e, 4, 390, 300, 1000, 500, t + 6);
    touch_down(&e, 5, 410, 370, 95, 1000, 500, t + 7);   /* touchpad */
    t2k_input_release_all(&e.in);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 0, mark) == 1, "release_all releases A");
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_SPACE, 0, mark) == 1, "release_all releases space");
    CHECK(count_rec(&e.out, 2, EV_KEY, BTN_LEFT, 0, mark) == 1, "release_all releases mouse");
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_HAT0X, mark) == 0, "release_all neutral hat X");
    bool ok = false;
    int cancel = 0;
    while (true) {
        struct te_msg m = read_tp_msg(&e, &ok);
        if (!ok) break;
        if (m.type == TE_MSG_SLOT_CANCEL) cancel++;
    }
    CHECK(cancel == 1, "release_all sends touchpad cancel");
    /* stick release_all must centre axes */
    int stick_mark = e.out.nrec;
    touch_down(&e, 3, 95, 350, 93, 1000, 500, t + 20);
    touch_move(&e, 3, 95 + 75, 350, 1000, 500, t + 21);
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_X, stick_mark) > 32000, "stick active before release_all");
    t2k_input_release_all(&e.in);
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_X, stick_mark) > 0,
          "release_all starts stick return from current value");
    t2k_input_tick(&e.in, t + 40);
    t2k_input_tick(&e.in, t + 80);
    int mid_x = last_rec_value(&e.out, 1, EV_ABS, ABS_X, stick_mark);
    CHECK(mid_x > 0 && mid_x < 32000, "release_all eases stick mid (%d)", mid_x);
    t2k_input_tick(&e.in, t + 40 + 120);
    CHECK(last_rec_value(&e.out, 1, EV_ABS, ABS_X, stick_mark) == 0, "release_all neutral stick X");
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

static void test_focus_release_preserves_touchpad(void)
{
    struct test_env e;
    env_init(&e, test_layout_json, 1000, 500, false);
    uint64_t t = 12000;
    bool ok = false;
    int mark = e.out.nrec;

    /* Hold a gamepad button and an empty-area touchpad slide together. */
    touch_down(&e, 0, 850, 350, 80, 1000, 500, t);       /* A */
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 1, mark) == 1,
          "focus release setup presses A");
    touch_down(&e, 1, 500, 120, 81, 1000, 500, t + 1);   /* empty-area touchpad */
    struct te_msg m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_DOWN, "focus release setup starts bg touchpad");
    int bg = m.slot;

    int rel_mark = e.out.nrec;
    t2k_input_release_controls(&e.in);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 0, rel_mark) == 1,
          "focus release releases held gamepad button");
    m = read_tp_msg(&e, &ok);
    CHECK(!ok, "focus release does not cancel active bg touchpad slot");

    /* Ongoing empty-area swipe must keep producing worker move events. */
    touch_move(&e, 1, 540, 140, 1000, 500, t + 2);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_MOVE && m.slot == bg,
          "focus release preserves active bg touchpad move");
    touch_up(&e, 1, t + 3);
    m = read_tp_msg(&e, &ok);
    CHECK(ok && m.type == TE_MSG_SLOT_UP && m.slot == bg,
          "focus release preserves active bg touchpad up");
    CHECK(e.state.orients[0].ctls[0].active_count == 0 &&
          e.state.orients[0].ctls[0].press_count == 0,
          "focus release still clears control visual state");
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
    uint32_t *fresh = calloc((size_t)snap.w * snap.h, sizeof(*fresh));
    CHECK(fresh != NULL, "fresh overlay allocation");
    if (fresh) {
        t2k_render_frame_on_clear_buffer(&snap, fresh, snap.w, snap.h);
        CHECK(memcmp(fresh, px, (size_t)snap.w * snap.h * sizeof(*px)) == 0,
              "fresh overlay matches explicitly cleared frame");
        free(fresh);
    }
    /* The fixed icon stays visible even with no layout controls and no fonts. */
    int count = snap.n_controls;
    snap.n_controls = 0;
    t2k_render_frame(&snap, px, snap.w, snap.h);
    CHECK((px[18 * snap.w + 500] & 255) > 220 && (px[22 * snap.w + 500] & 255) > 220 &&
          (px[26 * snap.w + 500] & 255) > 220 && (px[20 * snap.w + 500] & 255) < 120,
          "menu icon has three white strokes on a dark plate");
    snap.n_controls = count;
    t2k_render_frame(&snap, px, snap.w, snap.h);
    /* background transparent at empty spot */
    CHECK((px[5 * snap.w + 5] >> 24) == 0, "overlay background transparent");
    /* A button (rect px 800..900 x 300..400) drawn with a grey plate */
    int a_pixels = rect_nonzero(px, snap.w, snap.h, 800, 300, 100, 100);
    CHECK(a_pixels > 50, "button A glyph drawn (%d px)", a_pixels);
    uint32_t idle = px[320 * snap.w + 820];
    CHECK(idle == 0x7a1f1f1fu, "idle button has a grey translucent plate");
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
    CHECK(a_after != a_before, "pressed button changes its background");
    CHECK(px[320 * snap.w + 820] == 0x57575757u, "pressed plate is translucent white");
    touch_up(&e, 0, 12005);
    t2k_state_snapshot(&e.state, &e.cfg, &snap);
    t2k_render_frame(&snap, px, snap.w, snap.h);
    CHECK(px[320 * snap.w + 820] == idle, "button restores its grey plate after release");
    struct t2k_control *styled = (struct t2k_control *)find_ctl(&e.cfg, 0, "main", "a");
    CHECK(styled != NULL, "custom style fixture");
    if (styled) {
        styled->has_corners = true;
        styled->corners = 9;
        styled->bold = false;
        styled->italic = true;
        styled->text_align = -1;
        t2k_render_frame(&snap, px, snap.w, snap.h);
        CHECK(px[302 * snap.w + 802] == 0 && px[302 * snap.w + 897] != 0 &&
              px[397 * snap.w + 802] == 0 && px[397 * snap.w + 897] != 0,
              "independent left rounded corners");
        styled->has_corners = false;
        styled->bold = true;
        styled->italic = false;
        styled->text_align = 0;
    }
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

static void check_delta_frame(const struct t2k_snap *prev,
                             const struct t2k_snap *cur,
                             uint32_t *px, uint32_t *full,
                             int w, int h, const char *what,
                             bool expect_partial)
{
    int dx = 0, dy = 0, dw = 0, dh = 0;
    bool changed = t2k_render_frame_delta(prev, cur, px, w, h,
                                          &dx, &dy, &dw, &dh);
    memset(full, 0, (size_t)w * (size_t)h * sizeof(*full));
    t2k_render_frame(cur, full, w, h);
    CHECK(changed, "%s delta reports visual change", what);
    CHECK(memcmp(px, full, (size_t)w * (size_t)h * sizeof(*px)) == 0,
          "%s delta pixels match full render", what);
    CHECK(dx >= 0 && dy >= 0 && dx + dw <= w && dy + dh <= h &&
          dw > 0 && dh > 0, "%s delta rect valid (%d,%d %dx%d)",
          what, dx, dy, dw, dh);
    if (expect_partial)
        CHECK(dw * dh < w * h, "%s delta only damages changed area (%dx%d)", what, dw, dh);
}

static void test_renderer_delta(void)
{
    struct test_env e;
    env_init(&e, test_layout_json, 1000, 500, false);
    struct t2k_snap prev, cur;
    t2k_state_snapshot(&e.state, &e.cfg, &prev);
    uint32_t *px = calloc((size_t)prev.w * prev.h, sizeof(*px));
    uint32_t *full = calloc((size_t)prev.w * prev.h, sizeof(*full));
    CHECK(px && full, "delta render buffers allocated");
    if (!px || !full) { free(px); free(full); env_free(&e); return; }
    t2k_render_frame(&prev, px, prev.w, prev.h);
    int dx = 0, dy = 0, dw = 0, dh = 0;
    CHECK(!t2k_render_frame_delta(&prev, &prev, px, prev.w, prev.h,
                                  &dx, &dy, &dw, &dh),
          "identical snapshot produces no overlay frame");

    touch_down(&e, 0, 850, 350, 900, 1000, 500, 15000);
    t2k_state_snapshot(&e.state, &e.cfg, &cur);
    check_delta_frame(&prev, &cur, px, full, cur.w, cur.h,
                      "button press", true);
    prev = cur;

    touch_down(&e, 1, 95, 350, 901, 1000, 500, 15010);
    t2k_state_snapshot(&e.state, &e.cfg, &cur);
    check_delta_frame(&prev, &cur, px, full, cur.w, cur.h,
                      "joystick activation", true);
    prev = cur;
    touch_move(&e, 1, 165, 355, 1000, 500, 15020);
    t2k_state_snapshot(&e.state, &e.cfg, &cur);
    check_delta_frame(&prev, &cur, px, full, cur.w, cur.h,
                      "joystick drag", true);
    prev = cur;

    touch_up(&e, 1, 15030);
    t2k_state_snapshot(&e.state, &e.cfg, &cur);
    check_delta_frame(&prev, &cur, px, full, cur.w, cur.h,
                      "joystick release", true);
    prev = cur;
    touch_up(&e, 0, 15040);
    t2k_state_snapshot(&e.state, &e.cfg, &cur);
    check_delta_frame(&prev, &cur, px, full, cur.w, cur.h,
                      "button release", true);
    prev = cur;

    t2k_state_move_menu(&e.state, 0.2, 0.8);
    t2k_state_snapshot(&e.state, &e.cfg, &cur);
    check_delta_frame(&prev, &cur, px, full, cur.w, cur.h,
                      "menu move", true);
    prev = cur;

    touch_down(&e, 2, 825, 75, 902, 1000, 500, 15050);
    touch_up(&e, 2, 15055);
    t2k_state_snapshot(&e.state, &e.cfg, &cur);
    check_delta_frame(&prev, &cur, px, full, cur.w, cur.h,
                      "layer switch", false);

    free(px);
    free(full);
    env_free(&e);
}

static void test_renderer_camera_delta(void)
{
    static const char *cam_layout =
        "{\"schema\":\"touch2key.layout\",\"version\":1,"
        "\"controllers\":[{\"id\":\"kbd0\",\"type\":\"keyboard\",\"backend\":\"uinput\"}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\","
        "\"visible_when\":\"always\",\"controls\":["
        "{\"id\":\"a\",\"uuid\":\"u1\",\"type\":\"button\",\"label\":\"A\","
        "\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
        "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"space\"}},"
        "{\"id\":\"cam\",\"uuid\":\"u2\",\"type\":\"button\",\"label\":\"CAM\","
        "\"rect\":{\"x\":0.4,\"y\":0.1,\"w\":0.1,\"h\":0.1},\"visible_when\":\"camera\","
        "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"w\"}},"
        "{\"id\":\"gui\",\"uuid\":\"u3\",\"type\":\"button\",\"label\":\"GUI\","
        "\"rect\":{\"x\":0.7,\"y\":0.1,\"w\":0.1,\"h\":0.1},\"visible_when\":\"gui\","
        "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"s\"}}"
        "]}]}}}";
    struct test_env e;
    env_init(&e, cam_layout, 1000, 500, false);
    struct t2k_snap prev, cur;
    t2k_state_snapshot(&e.state, &e.cfg, &prev);
    uint32_t *px = calloc((size_t)prev.w * prev.h, sizeof(*px));
    uint32_t *full = calloc((size_t)prev.w * prev.h, sizeof(*full));
    CHECK(px && full, "camera delta buffers allocated");
    if (px && full) {
        t2k_render_frame(&prev, px, prev.w, prev.h);
        t2k_input_set_camera(&e.in, true);
        t2k_state_snapshot(&e.state, &e.cfg, &cur);
        check_delta_frame(&prev, &cur, px, full, cur.w, cur.h,
                          "camera enter", true);
        prev = cur;
        t2k_input_set_camera(&e.in, false);
        t2k_state_snapshot(&e.state, &e.cfg, &cur);
        check_delta_frame(&prev, &cur, px, full, cur.w, cur.h,
                          "camera leave", true);
    }
    free(px);
    free(full);
    env_free(&e);
}

static void test_wasd_joystick_render(void)
{
    const char *json =
        "{\"schema\":\"touch2key.layout\",\"version\":1,"
        "\"controllers\":[{\"id\":\"kbd0\",\"type\":\"keyboard\",\"backend\":\"uinput\"}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\","
        "\"visible_when\":\"always\",\"controls\":[{\"id\":\"wasd_joy\",\"uuid\":\"u1\","
        "\"type\":\"joystick\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.2,\"h\":0.2},"
        "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"wasd\"}}]}]}}}";
    char err[256] = "";
    struct t2k_config cfg;
    CHECK(t2k_config_parse(json, &cfg, err, sizeof(err)) == 0,
          "parse wasd layout: %s", err);
    struct t2k_state st;
    t2k_state_init(&st, &cfg);
    t2k_state_set_screen(&st, &cfg, 1000, 500);
    struct t2k_snap snap;
    t2k_state_snapshot(&st, &cfg, &snap);
    uint32_t *px = calloc((size_t)snap.w * snap.h, sizeof(*px));
    CHECK(px != NULL, "wasd render alloc");
    if (px) {
        t2k_render_frame(&snap, px, snap.w, snap.h);
        /* rect: x=100..200, y=50..150; joystick centre has the white knob. */
        uint32_t c = px[100 * snap.w + 150];
        CHECK((c >> 24) > 200 && (c & 0xff) > 150,
              "wasd joystick renders as analog stick with centred knob (0x%08x)", c);
        free(px);
    }
    t2k_state_destroy(&st);
    t2k_config_free(&cfg);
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

    /* Generic layer-shell compositor with virtual pointer support. */
    pr.layer_shell_available = true;
    pr.layer_shell_has_required = true;
    pr.virtual_pointer_available = true;
    pr.labwc_installed = true;
    CHECK(t2k_select_backend(T2K_BACKEND_AUTO, &pr, reason, sizeof(reason)) == T2K_BACKEND_NATIVE,
          "auto selects native when layer-shell and virtual pointer are available");
    CHECK(t2k_select_backend(T2K_BACKEND_NATIVE, &pr, reason, sizeof(reason)) == T2K_BACKEND_NATIVE,
          "explicit native accepted with virtual pointer");

    /* Running under Sway uses native layer-shell; there is no separate Sway backend. */
    pr.sway_available = true;
    CHECK(t2k_select_backend(T2K_BACKEND_AUTO, &pr, reason, sizeof(reason)) == T2K_BACKEND_NATIVE,
          "auto selects native on Sway");
    CHECK(t2k_select_backend(T2K_BACKEND_NATIVE, &pr, reason, sizeof(reason)) == T2K_BACKEND_NATIVE,
          "explicit native accepted on Sway");

    /* KWin-like: layer-shell exists but no zwlr_virtual_pointer_manager_v1. */
    pr.virtual_pointer_available = false;
    CHECK(t2k_select_backend(T2K_BACKEND_NATIVE, &pr, reason, sizeof(reason)) == T2K_BACKEND_UNAVAILABLE,
          "explicit native rejected without virtual pointer");
    CHECK(strstr(reason, "zwlr_virtual_pointer_manager_v1") != NULL,
          "native rejection mentions missing virtual pointer: %s", reason);
    CHECK(strstr(reason, "sway") == NULL && strstr(reason, "nested_labwc") != NULL,
          "native rejection suggests nested_labwc only: %s", reason);

    pr.labwc_installed = true;
#ifdef T2K_ENABLE_NESTED_LABWC
    CHECK(t2k_select_backend(T2K_BACKEND_AUTO, &pr, reason, sizeof(reason)) == T2K_BACKEND_NESTED_LABWC,
          "auto selects nested_labwc when native is unavailable");
#else
    CHECK(t2k_select_backend(T2K_BACKEND_AUTO, &pr, reason, sizeof(reason)) == T2K_BACKEND_UNAVAILABLE,
          "auto unavailable without virtual pointer when nested_labwc is disabled");
    CHECK(strstr(reason, "zwlr_virtual_pointer_manager_v1") != NULL,
          "auto failure reason mentions missing virtual pointer: %s", reason);
#endif

#ifdef T2K_ENABLE_NESTED_LABWC
    pr.labwc_installed = true;
    CHECK(t2k_select_backend(T2K_BACKEND_NESTED_LABWC, &pr, reason, sizeof(reason)) == T2K_BACKEND_NESTED_LABWC,
          "explicit nested_labwc accepted when installed");
    pr.labwc_installed = false;
    CHECK(t2k_select_backend(T2K_BACKEND_NESTED_LABWC, &pr, reason, sizeof(reason)) == T2K_BACKEND_UNAVAILABLE &&
          strstr(reason, "labwc executable not found") != NULL &&
          strstr(reason, "sway") == NULL,
          "explicit nested_labwc errors when labwc is missing: %s", reason);
    CHECK(t2k_select_backend(T2K_BACKEND_AUTO, &pr, reason, sizeof(reason)) == T2K_BACKEND_UNAVAILABLE &&
          strstr(reason, "install labwc") != NULL && strstr(reason, "sway") == NULL,
          "auto unavailable when labwc is missing mentions labwc only: %s", reason);
#else
    CHECK(t2k_select_backend(T2K_BACKEND_NESTED_LABWC, &pr, reason, sizeof(reason)) == T2K_BACKEND_UNAVAILABLE &&
          strstr(reason, "disabled") != NULL,
          "nested_labwc reports unavailable when disabled at build time: %s", reason);
#endif

    /* GNOME-like: no layer-shell. */
    memset(&pr, 0, sizeof(pr));
#ifdef T2K_ENABLE_NESTED_LABWC
    pr.labwc_installed = true;
    CHECK(t2k_select_backend(T2K_BACKEND_AUTO, &pr, reason, sizeof(reason)) == T2K_BACKEND_NESTED_LABWC,
          "auto selects nested_labwc without layer-shell");
#else
    CHECK(t2k_select_backend(T2K_BACKEND_AUTO, &pr, reason, sizeof(reason)) == T2K_BACKEND_UNAVAILABLE,
          "auto unavailable without layer-shell when nested_labwc is disabled");
#endif

    enum t2k_backend removed = T2K_BACKEND_AUTO;
    CHECK(t2k_parse_backend("sway", &removed) < 0,
          "separate sway backend is rejected; Sway uses native_layer_shell");
    CHECK(t2k_parse_backend("nested_sway", &removed) < 0,
          "removed nested_sway backend is rejected");
}

static void test_pointer_options(void)
{
    const char *layout =
        "{\"version\":1,\"cursor_idle_hide_ms\":0,\"touchscreen_hide_cursor\":false,\"touchpad\":{\"tap_to_cli"
        "ck\":false,\"double_tap_right_click\":true,\"two_finger_right_click\":false,\"tap_drag\":false,\"dou"
        "ble_tap_ms\":290},\"gestures\":{\"enabled\":true,\"gui\":{\"tap\":\"left\",\"hold\":\"none\"},\"windows\":[{\""
        "app_id\":\"minecraft\",\"camera\":{\"tap\":\"right\",\"hold\":\"left\",\"hold_ms\":280},\"gui\":{\"enabled\":fa"
        "lse}},{\"title\":\"Settings\",\"gui\":{\"tap\":\"right\",\"hold\":\"left\"}}]},\"controllers\":[{\"id\":\"kbd\","
        "\"type\":\"keyboard\",\"backend\":\"uinput\"}],\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\""
        "uuid\":\"l\",\"visible_when\":\"always\",\"controls\":[{\"id\":\"walk\",\"uuid\":\"w\",\"type\":\"joystick\",\"vis"
        "ible_when\":\"camera\",\"rect\":{\"x\":0.03,\"y\":0.4,\"w\":0.4,\"h\":0.4},\"bind\":{\"device\":\"kbd\",\"semant"
        "ic\":\"wasd\"}},{\"id\":\"jump\",\"uuid\":\"j\",\"type\":\"button\",\"visible_when\":\"gui\",\"rect\":{\"x\":0.03,\""
        "y\":0.4,\"w\":0.4,\"h\":0.4},\"bind\":{\"device\":\"kbd\",\"semantic\":\"space\"}}]}]}}}";
    struct test_env e;
    env_init(&e, layout, 1000, 500, false);
    struct t2k_pointer_options *p = &e.cfg.pointer;
    CHECK(!p->cursor_idle_hide_ms && !p->hide_on_touch, "cursor policy");
    CHECK(!p->tap_to_click && !p->tap_drag && p->double_tap_right_click &&
          !p->two_finger_right_click && p->double_tap_ms == 290, "tap flags");
    CHECK(e.cfg.gamepad_controller == -1, "keyboard-only layout");
    const struct t2k_gesture *g = t2k_gesture_for(p, "minecraft", "", true);
    CHECK(g && g->tap == BTN_RIGHT && g->hold == BTN_LEFT && g->hold_ms == 280,
          "camera override");
    CHECK(!t2k_gesture_for(p, "minecraft", "", false), "disabled GUI override");
    CHECK(!t2k_gesture_for(p, "other", "", true), "camera mapping must not leak");
    g = t2k_gesture_for(p, "other", "", false);
    CHECK(g && g->tap == BTN_LEFT && !g->hold, "global GUI default");
    g = t2k_gesture_for(p, "other", "Settings", false);
    CHECK(g && g->tap == BTN_RIGHT && g->hold == BTN_LEFT, "title override");
    p->gestures_enabled = false;
    CHECK(!t2k_gesture_for(p, "minecraft", "", true), "gesture master switch");

    uint64_t t = t2k_mono_ms();
    struct t2k_snap snap;
    t2k_state_snapshot(&e.state, &e.cfg, &snap);
    CHECK(snap.n_controls == 1 && !strcmp(snap.ctls[0].cfg->id, "jump"), "GUI snapshot");
    touch_down(&e, 0, 110, 300, 1, 1000, 500, t);
    CHECK(e.out.key_ref[KEY_SPACE] == 1, "GUI key hit");
    t2k_input_set_camera(&e.in, true);
    CHECK(e.out.key_ref[KEY_SPACE] == 0, "hidden button released");
    touch_up(&e, 0, ++t);
    t2k_state_snapshot(&e.state, &e.cfg, &snap);
    CHECK(snap.n_controls == 1 && !strcmp(snap.ctls[0].cfg->id, "walk"), "camera snapshot");
    touch_down(&e, 0, 110, 300, 2, 1000, 500, ++t);
    touch_move(&e, 0, 110, 296, 1000, 500, ++t);
    CHECK(!e.out.key_ref[KEY_W] && !e.out.key_ref[KEY_SPACE], "deadzone and hidden key");
    touch_move(&e, 0, 110, 220, 1000, 500, ++t);
    CHECK(e.out.key_ref[KEY_W] == 1, "W forward");
    touch_move(&e, 0, 170, 240, 1000, 500, ++t);
    CHECK(e.out.key_ref[KEY_W] == 1 && e.out.key_ref[KEY_D] == 1, "W+D diagonal");
    t2k_outputs_key_press(&e.out, KEY_W);
    touch_move(&e, 0, 50, 360, 1000, 500, ++t);
    CHECK(e.out.key_ref[KEY_W] == 1 && !e.out.key_ref[KEY_D] &&
          e.out.key_ref[KEY_A] && e.out.key_ref[KEY_S], "A+S and shared W");
    t2k_outputs_key_release(&e.out, KEY_W);
    touch_move(&e, 0, 110, 300, 1000, 500, ++t);
    CHECK(!e.out.key_ref[KEY_A] && !e.out.key_ref[KEY_S], "neutral releases keys");
    touch_move(&e, 0, 180, 300, 1000, 500, ++t);
    touch_up(&e, 0, ++t);
    CHECK(!e.out.key_ref[KEY_D], "WASD releases on lift");
    touch_down(&e, 0, 110, 300, 3, 1000, 500, ++t);
    touch_move(&e, 0, 110, 220, 1000, 500, ++t);
    t2k_input_set_camera(&e.in, false);
    CHECK(!e.out.key_ref[KEY_W] && !e.out.key_ref[KEY_SPACE], "hide without retargeting");
    env_free(&e);

    const char *bad[] = {
        "\"cursor_idle_hide_ms\":-1", "\"touchscreen_hide_cursor\":1",
        "\"touchpad\":{\"double_tap_ms\":10}", "\"gestures\":{\"gui\":{\"tap\":\"bad\"}}",
        "\"gestures\":{\"windows\":[{}]}", "\"gestures\":{\"windows\":[{\"title\":\"\"}]}"
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
        char buf[8192], err[256];
        snprintf(buf, sizeof(buf), "{%s,%s", bad[i], test_layout_json + 1);
        CHECK(t2k_config_parse(buf, &e.cfg, err, sizeof(err)) < 0, "reject %s", bad[i]);
    }
}


static void test_touchscreen_bindings_and_mapping(void)
{
    char err[256] = "";
    struct t2k_config cfg;
    const char *base =
        "\"schema\":\"touch2key.layout\",\"version\":1,"
        "\"touch_mode\":\"touchscreen_blocked\","
        "\"controllers\":[{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"uinput\"}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\",\"visible_when\":\"always\",\"controls\":[]}]}}";
    char buf[4096];
    snprintf(buf, sizeof(buf),
             "{%s,\"touchscreens\":[{\"device\":\"/dev/input/event5\",\"output\":\"DSI-1\"},"
             "{\"device\":\"ID_PATH=pci-0000:00:14.0-usb-0:2:1.0\",\"output\":\"HDMI-A-1\"}]}",
             base);
    CHECK(t2k_config_parse(buf, &cfg, err, sizeof(err)) == 0,
          "parse touchscreen output bindings (%s)", err);
    CHECK(cfg.n_touchscreens == 2 &&
          !strcmp(cfg.touchscreens[0].device, "/dev/input/event5") &&
          !strcmp(cfg.touchscreens[0].output, "DSI-1") &&
          !strcmp(cfg.touchscreens[1].output, "HDMI-A-1"),
          "touchscreen binding fields preserved");
    t2k_config_free(&cfg);

    const char *bad_entries[] = {
        "\"touchscreens\":{}",
        "\"touchscreens\":[{}]",
        "\"touchscreens\":[{\"device\":\"event5\"}]",
        "\"touchscreens\":[{\"output\":\"DSI-1\"}]",
        "\"touchscreens\":[{\"device\":\"\",\"output\":\"DSI-1\"}]",
        "\"touchscreens\":[{\"device\":\"event5\",\"output\":\"\"}]",
        "\"touchscreens\":[{\"device\":\"event5\",\"output\":\"DSI-1\"},"
        "{\"device\":\"event5\",\"output\":\"HDMI-A-1\"}]"
    };
    for (size_t i = 0; i < sizeof(bad_entries) / sizeof(*bad_entries); i++) {
        snprintf(buf, sizeof(buf), "{%s,%s}", base, bad_entries[i]);
        CHECK(t2k_config_parse(buf, &cfg, err, sizeof(err)) < 0,
              "reject invalid touchscreens binding %zu", i);
    }

#ifdef T2K_HAVE_LIBINPUT
    double x = 0, y = 0;
    t2k_touch_iso_map_point(0, 0.25, 0.75, 0, 0, 200, 100,
                            0, 0, 200, 100, &x, &y);
    CHECK(fabs(x - 50.0) < 0.001 && fabs(y - 75.0) < 0.001,
          "touch map normal (%f,%f)", x, y);

    /* Logical output offset in a multi-output layout; overlay local origin
     * subtracts its own layout offset. */
    t2k_touch_iso_map_point(0, 0.25, 0.50, 1524, 300, 1920, 1080,
                            1524, 300, 1920, 1080, &x, &y);
    CHECK(fabs(x - 480.0) < 0.001 && fabs(y - 540.0) < 0.001,
          "touch map layout offset (%f,%f)", x, y);

    /* wl_output_transform enum values (Sway IPC names are converted first). */
    t2k_touch_iso_map_point(1, 0.20, 0.10, 0, 0, 200, 100,
                            0, 0, 200, 100, &x, &y);
    CHECK(fabs(x - 180.0) < 0.001 && fabs(y - 20.0) < 0.001,
          "touch map transform 90 (%f,%f)", x, y);
    t2k_touch_iso_map_point(2, 0.20, 0.10, 0, 0, 200, 100,
                            0, 0, 200, 100, &x, &y);
    CHECK(fabs(x - 160.0) < 0.001 && fabs(y - 90.0) < 0.001,
          "touch map transform 180 (%f,%f)", x, y);
    t2k_touch_iso_map_point(3, 0.20, 0.10, 0, 0, 200, 100,
                            0, 0, 200, 100, &x, &y);
    CHECK(fabs(x - 20.0) < 0.001 && fabs(y - 80.0) < 0.001,
          "touch map transform 270 (%f,%f)", x, y);
    t2k_touch_iso_map_point(5, 0.20, 0.10, 0, 0, 200, 100,
                            0, 0, 200, 100, &x, &y);
    CHECK(fabs(x - 20.0) < 0.001 && fabs(y - 20.0) < 0.001,
          "touch map flipped-90 (%f,%f)", x, y);

    t2k_touch_iso_map_point(0, 0.25, 0.50, 0, 0, 200, 100,
                            0, 0, 100, 50, &x, &y);
    CHECK(fabs(x - 50.0) < 0.001 && fabs(y - 49.0) < 0.001,
          "touch map clamps to overlay local bounds (%f,%f)", x, y);
    t2k_touch_iso_map_point(0, -1.0, 2.0, 0, 0, 200, 100,
                            0, 0, 200, 100, &x, &y);
    CHECK(fabs(x - 0.0) < 0.001 && fabs(y - 99.0) < 0.001,
          "touch map clamps normalized input (%f,%f)", x, y);
#endif
}

static void test_sway_hit_coordinates(void)
{
    struct t2k_overlay ov = { .width = 3048, .height = 2032,
                              .surface_w = 1524, .surface_h = 1016 };
    double x, y;
    t2k_overlay_set_output_layout(&ov, -1524, 120, -1524, -100, 3444, 1300);
    t2k_overlay_to_sway_point(&ov, 200, 80, &x, &y);
    CHECK(x == -1424 && y == 160, "Sway negative output origin (%f,%f)", x, y);
    t2k_overlay_set_output_layout(&ov, 1920, -100, -640, -100, 4084, 1300);
    t2k_overlay_to_sway_point(&ov, 201, 81, &x, &y);
    CHECK(x == 2020.5 && y == -59.5, "Sway offset after layout change (%f,%f)", x, y);
    t2k_overlay_set_output_layout(&ov, 0, 0, 0, 0, 0, 0);
    t2k_overlay_to_sway_point(&ov, 200, 80, &x, &y);
    CHECK(x == 100 && y == 40, "Sway local fallback (%f,%f)", x, y);
}

static void test_layout_touch_mode(void)
{
    char dir[] = "/tmp/t2k-mode-XXXXXX", a[96], b[96], err[256] = "";
    static const char data[] =
        "{\"version\":1,\"name\":\"布局甲\",\"controllers\":[],\"extra\":{\"touch_mode\":\"untouched\"},"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\",\"controls\":[]}]}}}";
    if (!mkdtemp(dir)) { CHECK(false, "mode test directory"); return; }
    snprintf(a, sizeof(a), "%s/a.json", dir);
    snprintf(b, sizeof(b), "%s/b.json", dir);
    FILE *file = fopen(a, "w");
    struct stat st, stale;
    struct t2k_config cfg;
    if (!file) { CHECK(false, "mode fixture"); goto done; }
    fputs(data, file);
    fclose(file);
    if (stat(a, &st)) { CHECK(false, "mode stat"); goto done; }
    stale = st;
    CHECK(!t2k_save_touch_mode(a, b, &st, T2K_TOUCHSCREEN, err, sizeof(err)), "copy mode %s", err);
    CHECK(t2k_save_touch_mode(a, b, &st, T2K_TOUCHPAD, err, sizeof(err)) != 0, "protect existing copy");
    char *raw = t2k_read_file(a, NULL, err, sizeof(err));
    CHECK(raw && !strcmp(raw, data), "preserve original template");
    free(raw);
    CHECK(!t2k_save_touch_mode(a, a, &st, T2K_TOUCHSCREEN_BLOCKED, err, sizeof(err)), "save A %s", err);
    CHECK(t2k_save_touch_mode(a, a, &stale, T2K_TOUCHPAD, err, sizeof(err)) != 0, "reject stale revision");
    CHECK(!t2k_config_load(b, &cfg, err, sizeof(err)) && cfg.touch_mode == T2K_TOUCHSCREEN,
          "separate mode B %s", err);
    CHECK(!stat(b, &st) && !t2k_save_touch_mode(b, b, &st, T2K_TOUCHPAD, err, sizeof(err)),
          "replace B mode %s", err);
    CHECK(!t2k_config_load(b, &cfg, err, sizeof(err)) && cfg.touch_mode == T2K_TOUCHPAD,
          "reload B %s", err);
    CHECK(!t2k_config_load(a, &cfg, err, sizeof(err)) && cfg.touch_mode == T2K_TOUCHSCREEN_BLOCKED,
          "retain A mode %s", err);
    raw = t2k_read_file(b, NULL, err, sizeof(err));
    CHECK(raw && strstr(raw, "\"touch_mode\":\"untouched\"") && strstr(raw, "布局甲"),
          "preserve unknown fields and UTF-8");
    free(raw);
done:
    unlink(a);
    unlink(b);
    rmdir(dir);
}

int main(void)
{
    test_layout_touch_mode();
    test_sway_hit_coordinates();
    test_json_parser();
    test_config_validation();
    test_pointer_options();
    test_semantics_and_multipad_outputs();
    test_button_refcount_and_slip();
    test_joystick_dpad();
    test_touchpad_mouse();
    test_touchpad_with_sticks();
    test_touchscreen_blocked_mode();
    test_touchscreen_bindings_and_mapping();
    test_fixed_gui_key();
    test_keyboard_combo();
    test_multitouch_concurrent();
    test_layers_and_exit();
    test_direct_and_resize();
    test_output_trigger_hat_and_release_all();
    test_focus_release_preserves_touchpad();
    test_renderer();
    test_renderer_delta();
    test_renderer_camera_delta();
    test_wasd_joystick_render();
    test_default_layout_render_sizes();
    test_backend_selection();
    if (g_failures) {
        fprintf(stderr, "RESULT: FAIL (%d/%d checks failed)\n", g_failures, g_checks);
        return 1;
    }
    printf("RESULT: PASS (%d checks)\n", g_checks);
    return 0;
}
