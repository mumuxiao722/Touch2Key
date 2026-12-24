/* Independent control behavior tests (no physical device required).
 * SPDX-License-Identifier: GPL-3.0-only
 */
#define _GNU_SOURCE
#include "config.h"
#include "input.h"
#include "output.h"
#include "semantics.h"
#include "state.h"
#include "te_ipc.h"
#include "util.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int g_checks;
static int g_failures;

#define CHECK(cond, fmt, ...) do {     g_checks++;     if (!(cond)) {         g_failures++;         fprintf(stderr, "FAIL %s:%d: " fmt "\n", __func__, __LINE__, ##__VA_ARGS__);     } } while (0)

static const char *actions_layout_json =
"{"
"\"schema\":\"touch2key.layout\",\"version\":1,\"name\":\"actions-test\",\"combo_delay_ms\":30,"
"\"controllers\":["
"{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"uinput\",\"primary\":true},"
"{\"id\":\"kbd0\",\"type\":\"keyboard\",\"backend\":\"uinput\"},"
"{\"id\":\"mouse0\",\"type\":\"mouse\",\"backend\":\"touchpad-worker\"}],"
"\"orientations\":{\"landscape\":{\"touch_rotation\":0,\"layers\":["
"{\"id\":\"main\",\"uuid\":\"actions-main\",\"visible_when\":\"layer_active:main\",\"controls\":["
"{\"id\":\"toggle_key\",\"uuid\":\"u1\",\"type\":\"button\",\"rect\":{\"x\":0.02,\"y\":0.02,\"w\":0.1,\"h\":0.1},"
"\"bind\":{\"device\":\"kbd0\",\"semantic\":\"space\"},\"toggle\":true},"
"{\"id\":\"toggle_l3\",\"uuid\":\"u2\",\"type\":\"button\",\"rect\":{\"x\":0.14,\"y\":0.02,\"w\":0.1,\"h\":0.1},"
"\"bind\":{\"device\":\"pad0\",\"semantic\":\"left_stick_click\"},\"toggle\":true},"
"{\"id\":\"toggle_swipe\",\"uuid\":\"u3\",\"type\":\"button\",\"rect\":{\"x\":0.26,\"y\":0.02,\"w\":0.1,\"h\":0.1},"
"\"bind\":{\"device\":\"kbd0\",\"semantic\":\"f1\"},\"toggle\":true,\"swipe\":true,\"deadzone\":0.1},"
"{\"id\":\"swipe_key\",\"uuid\":\"u4\",\"type\":\"button\",\"rect\":{\"x\":0.38,\"y\":0.02,\"w\":0.1,\"h\":0.1},"
"\"bind\":{\"device\":\"kbd0\",\"semantic\":\"enter\"},\"swipe\":true,\"deadzone\":0.1},"
"{\"id\":\"repeat_key\",\"uuid\":\"u5\",\"type\":\"button\",\"rect\":{\"x\":0.50,\"y\":0.02,\"w\":0.1,\"h\":0.1},"
"\"bind\":{\"device\":\"kbd0\",\"semantic\":\"f2\"},\"repeat_ms\":100},"
"{\"id\":\"repeat_pad\",\"uuid\":\"u6\",\"type\":\"button\",\"rect\":{\"x\":0.62,\"y\":0.02,\"w\":0.1,\"h\":0.1},"
"\"bind\":{\"device\":\"pad0\",\"semantic\":\"south\"},\"repeat_ms\":100},"
"{\"id\":\"follow_mouse\",\"uuid\":\"u7\",\"type\":\"button\",\"rect\":{\"x\":0.74,\"y\":0.02,\"w\":0.1,\"h\":0.1},"
"\"bind\":{\"device\":\"mouse0\",\"semantic\":\"left_button\"},\"follow_mouse\":true},"
"{\"id\":\"wheel_up\",\"uuid\":\"u8\",\"type\":\"button\",\"rect\":{\"x\":0.86,\"y\":0.02,\"w\":0.1,\"h\":0.1},"
"\"bind\":{\"device\":\"mouse0\",\"semantic\":\"wheel_up\"},\"repeat_ms\":100},"
"{\"id\":\"wheel_down\",\"uuid\":\"u9\",\"type\":\"button\",\"rect\":{\"x\":0.02,\"y\":0.16,\"w\":0.1,\"h\":0.1},"
"\"bind\":{\"device\":\"mouse0\",\"semantic\":\"wheel_down\"}},"
"{\"id\":\"swipe_follow\",\"uuid\":\"u21\",\"type\":\"button\",\"rect\":{\"x\":0.66,\"y\":0.16,\"w\":0.1,\"h\":0.1},"
"\"bind\":{\"device\":\"mouse0\",\"semantic\":\"middle_button\"},\"follow_mouse\":true,\"swipe\":true,\"deadzone\":0.1},"
"{\"id\":\"wasd_joy\",\"uuid\":\"u10\",\"type\":\"joystick\",\"rect\":{\"x\":0.02,\"y\":0.35,\"w\":0.3,\"h\":0.3},"
"\"bind\":{\"device\":\"kbd0\",\"semantic\":\"wasd\"}},"
"{\"id\":\"wasd_dpad\",\"uuid\":\"u11\",\"type\":\"dpad\",\"rect\":{\"x\":0.35,\"y\":0.35,\"w\":0.3,\"h\":0.3},"
"\"bind\":{\"device\":\"kbd0\",\"semantic\":\"wasd\"},\"deadzone\":0.2,\"hysteresis_deg\":8,"
"\"directions\":[\"up\",\"down\",\"left\",\"right\"]},"
"{\"id\":\"combo_toggle\",\"uuid\":\"u12\",\"type\":\"button\",\"rect\":{\"x\":0.70,\"y\":0.35,\"w\":0.1,\"h\":0.1},"
"\"bind\":{\"device\":\"kbd0\",\"semantic\":\"combo:left_ctrl+c\"},\"toggle\":true},"
"{\"id\":\"combo_repeat\",\"uuid\":\"u13\",\"type\":\"button\",\"rect\":{\"x\":0.82,\"y\":0.35,\"w\":0.1,\"h\":0.1},"
"\"bind\":{\"device\":\"kbd0\",\"semantic\":\"combo:left_alt+x\"},\"repeat_ms\":100},"
"{\"id\":\"menu\",\"uuid\":\"u14\",\"type\":\"layer_switch_button\",\"rect\":{\"x\":0.92,\"y\":0.35,\"w\":0.06,\"h\":0.06},"
"\"target_layer\":\"gui\"},"
"{\"id\":\"cam_toggle\",\"uuid\":\"u15\",\"type\":\"button\",\"rect\":{\"x\":0.02,\"y\":0.72,\"w\":0.1,\"h\":0.1},"
"\"bind\":{\"device\":\"kbd0\",\"semantic\":\"f3\"},\"toggle\":true,\"visible_when\":\"camera\"},"
"{\"id\":\"gui_toggle\",\"uuid\":\"u16\",\"type\":\"button\",\"rect\":{\"x\":0.15,\"y\":0.72,\"w\":0.1,\"h\":0.1},"
"\"bind\":{\"device\":\"kbd0\",\"semantic\":\"f4\"},\"toggle\":true,\"visible_when\":\"gui\"},"
"{\"id\":\"plain_key\",\"uuid\":\"u17\",\"type\":\"button\",\"rect\":{\"x\":0.30,\"y\":0.72,\"w\":0.1,\"h\":0.1},"
"\"bind\":{\"device\":\"kbd0\",\"semantic\":\"left_shift\"}},"
"{\"id\":\"swipe_repeat\",\"uuid\":\"u18\",\"type\":\"button\",\"rect\":{\"x\":0.42,\"y\":0.72,\"w\":0.1,\"h\":0.1},"
"\"bind\":{\"device\":\"kbd0\",\"semantic\":\"f5\"},\"swipe\":true,\"repeat_ms\":100,\"deadzone\":0.1},"
"{\"id\":\"swipe_layer\",\"uuid\":\"u19\",\"type\":\"layer_switch_button\",\"rect\":{\"x\":0.54,\"y\":0.72,\"w\":0.1,\"h\":0.1},"
"\"target_layer\":\"gui\",\"swipe\":true,\"deadzone\":0.1},"
"{\"id\":\"swipe_wheel\",\"uuid\":\"u20\",\"type\":\"button\",\"rect\":{\"x\":0.66,\"y\":0.72,\"w\":0.1,\"h\":0.1},"
"\"bind\":{\"device\":\"mouse0\",\"semantic\":\"wheel_up\"},\"swipe\":true,\"deadzone\":0.1}"
"]},"
"{\"id\":\"gui\",\"uuid\":\"actions-gui\",\"visible_when\":\"layer_active:gui\",\"controls\":["
"{\"id\":\"resume\",\"uuid\":\"u22\",\"type\":\"layer_switch_button\",\"rect\":{\"x\":0.02,\"y\":0.45,\"w\":0.1,\"h\":0.1},"
"\"target_layer\":\"main\"}"
"]}]}}}";

struct test_env {
    struct t2k_config cfg;
    struct t2k_state state;
    struct t2k_outputs out;
    struct t2k_input in;
    struct t2k_worker worker;
    int sv[2];
};

struct msg_list {
    struct te_msg m[96];
    int n;
};

static void env_init(struct test_env *e, const char *json)
{
    memset(e, 0, sizeof(*e));
    char err[512] = "";
    CHECK(t2k_config_parse(json, &e->cfg, err, sizeof(err)) == 0,
          "parse layout: %s", err);
    t2k_state_init(&e->state, &e->cfg);
    t2k_state_set_screen(&e->state, &e->cfg, 1000, 500);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, e->sv) == 0,
          "socketpair: %s", strerror(errno));
    int fl = fcntl(e->sv[1], F_GETFL, 0);
    fcntl(e->sv[1], F_SETFL, fl | O_NONBLOCK);
    memset(&e->worker, 0, sizeof(e->worker));
    e->worker.fd = e->sv[0];
    e->worker.pid = -1;
    CHECK(t2k_outputs_open(&e->out, NULL, true, err, sizeof(err)) == 0,
          "outputs open: %s", err);
    t2k_input_init(&e->in, &e->cfg, &e->state, &e->out, &e->worker);
    t2k_input_tick(&e->in, 100);
}

static void env_free(struct test_env *e)
{
    t2k_outputs_close(&e->out);
    close(e->sv[0]);
    close(e->sv[1]);
    t2k_state_destroy(&e->state);
    t2k_config_free(&e->cfg);
}

static void touch_down(struct test_env *e, int slot, double x, double y, uint64_t now)
{
    t2k_input_touch_down(&e->in, slot, x, y);
    t2k_input_touch_frame(&e->in, now);
}

static void touch_move(struct test_env *e, int slot, double x, double y, uint64_t now)
{
    t2k_input_touch_move(&e->in, slot, x, y);
    t2k_input_touch_frame(&e->in, now);
}

static void touch_up(struct test_env *e, int slot, uint64_t now)
{
    t2k_input_touch_up(&e->in, slot);
    t2k_input_touch_frame(&e->in, now);
}

static void tap(struct test_env *e, int slot, double x, double y, uint64_t now)
{
    touch_down(e, slot, x, y, now);
    touch_up(e, slot, now + 5);
}

static void drain_msgs(struct test_env *e, struct msg_list *ml)
{
    ml->n = 0;
    while (ml->n < (int)(sizeof(ml->m) / sizeof(ml->m[0]))) {
        struct te_msg m;
        memset(&m, 0, sizeof(m));
        ssize_t n = read(e->sv[1], &m, sizeof(m));
        if (n != (ssize_t)sizeof(m)) break;
        ml->m[ml->n++] = m;
    }
}

static int count_msg(const struct msg_list *ml, uint32_t type)
{
    int n = 0;
    for (int i = 0; i < ml->n; i++)
        if (ml->m[i].type == type) n++;
    return n;
}

static int count_rec(const struct t2k_outputs *o, int dev, int type, int code,
                     int value, int from)
{
    int n = 0;
    for (int i = from; i < o->nrec; i++) {
        const struct t2k_out_rec *r = &o->rec[i];
        if (r->dev == dev && r->type == type && r->code == code &&
            r->value == value)
            n++;
    }
    return n;
}

static int find_rec_index(const struct t2k_outputs *o, int dev, int type,
                          int code, int value, int from)
{
    for (int i = from; i < o->nrec; i++) {
        const struct t2k_out_rec *r = &o->rec[i];
        if (r->dev == dev && r->type == type && r->code == code &&
            r->value == value)
            return i;
    }
    return -1;
}

static const struct t2k_control *find_ctl(struct test_env *e, const char *id,
                                          int *out_rt)
{
    for (int oi = 0; oi < e->cfg.n_orientations; oi++) {
        const struct t2k_orientation *o = &e->cfg.orientations[oi];
        const struct t2k_orient_rt *rt = &e->state.orients[oi];
        for (int li = 0; li < o->n_layers; li++) {
            const struct t2k_layer *l = &o->layers[li];
            for (int ci = 0; ci < l->n_controls; ci++) {
                if (strcmp(l->controls[ci].id, id) == 0) {
                    if (out_rt) *out_rt = rt->layer_first[li] + ci;
                    return &l->controls[ci];
                }
            }
        }
    }
    return NULL;
}

static int press_count(struct test_env *e, const char *id)
{
    int rt = -1;
    const struct t2k_control *c = find_ctl(e, id, &rt);
    if (!c || rt < 0) return -1;
    return e->state.orients[e->state.orient_idx].ctls[rt].press_count;
}

static void parse_one_control(const char *ctl_json, struct t2k_config *cfg,
                              char *err, size_t errlen)
{
    char buf[4096];
    snprintf(buf, sizeof(buf),
             "{\"schema\":\"touch2key.layout\",\"version\":1,"
             "\"controllers\":["
             "{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"uinput\"},"
             "{\"id\":\"kbd0\",\"type\":\"keyboard\",\"backend\":\"uinput\"},"
             "{\"id\":\"mouse0\",\"type\":\"mouse\",\"backend\":\"touchpad-worker\"}],"
             "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"m\","
             "\"visible_when\":\"always\",\"controls\":[%s]}]}}}",
             ctl_json);
    t2k_config_parse(buf, cfg, err, errlen);
}

static void test_config_and_semantics(void)
{
    struct t2k_config cfg;
    char err[512] = "";
    const char *base_btn =
        "{\"id\":\"a\",\"uuid\":\"u-a\",\"type\":\"button\","
        "\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
        "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"space\"}}";

    parse_one_control(base_btn, &cfg, err, sizeof(err));
    CHECK(cfg.n_orientations == 1, "base control parses: %s", err);
    const struct t2k_control *c = &cfg.orientations[0].layers[0].controls[0];
    CHECK(!c->toggle && !c->follow_mouse && !c->swipe && c->repeat_ms == 0,
          "v1 defaults for control behavior fields");
    CHECK(c->action.kind == ACT_KEY && c->action.key_code == KEY_SPACE,
          "existing key semantic intact");
    t2k_config_free(&cfg);

    const char *wasd_joy =
        "{\"id\":\"w\",\"uuid\":\"u-w\",\"type\":\"joystick\","
        "\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.2,\"h\":0.2},"
        "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"wasd\"}}";
    parse_one_control(wasd_joy, &cfg, err, sizeof(err));
    CHECK(cfg.n_orientations == 1, "wasd joystick parses: %s", err);
    c = &cfg.orientations[0].layers[0].controls[0];
    CHECK(c->action.kind == ACT_WASD &&
          c->action.directions[0] == KEY_W && c->action.directions[1] == KEY_S &&
          c->action.directions[2] == KEY_A && c->action.directions[3] == KEY_D,
          "default directions order up/down/left/right are W/S/A/D");
    t2k_config_free(&cfg);

    const char *wasd_dpad =
        "{\"id\":\"w\",\"uuid\":\"u-w\",\"type\":\"dpad\","
        "\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.2,\"h\":0.2},"
        "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"wasd\"},"
        "\"directions\":[\"up\",\"down\",\"left\",\"right\"]}";
    parse_one_control(wasd_dpad, &cfg, err, sizeof(err));
    CHECK(cfg.n_orientations == 1, "dpad wasd with directions parses: %s", err);
    c = &cfg.orientations[0].layers[0].controls[0];
    CHECK(c->action.kind == ACT_WASD &&
          c->action.directions[0] == KEY_UP && c->action.directions[1] == KEY_DOWN &&
          c->action.directions[2] == KEY_LEFT && c->action.directions[3] == KEY_RIGHT,
          "custom directions resolve existing key names");
    t2k_config_free(&cfg);

    const char *wasd_bind_dirs =
        "{\"id\":\"w\",\"uuid\":\"u-w\",\"type\":\"joystick\","
        "\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.2,\"h\":0.2},"
        "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"wasd\","
        "\"directions\":[\"w\",\"s\",\"a\",\"d\"]}}";
    parse_one_control(wasd_bind_dirs, &cfg, err, sizeof(err));
    CHECK(cfg.n_orientations == 1, "bind-level directions accepted: %s", err);
    t2k_config_free(&cfg);

    const char *mouse_wheel =
        "{\"id\":\"wu\",\"uuid\":\"u-wu\",\"type\":\"button\","
        "\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
        "\"bind\":{\"device\":\"mouse0\",\"semantic\":\"wheel_up\"}}";
    parse_one_control(mouse_wheel, &cfg, err, sizeof(err));
    CHECK(cfg.n_orientations == 1, "wheel_up parses: %s", err);
    c = &cfg.orientations[0].layers[0].controls[0];
    CHECK(c->action.kind == ACT_MOUSE_WHEEL && c->action.wheel_delta == 1,
          "wheel_up delta +1");
    t2k_config_free(&cfg);

    const char *mouse_wheel_down =
        "{\"id\":\"wd\",\"uuid\":\"u-wd\",\"type\":\"button\","
        "\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
        "\"bind\":{\"device\":\"mouse0\",\"semantic\":\"wheel_down\"}}";
    parse_one_control(mouse_wheel_down, &cfg, err, sizeof(err));
    c = &cfg.orientations[0].layers[0].controls[0];
    CHECK(cfg.n_orientations == 1 && c->action.kind == ACT_MOUSE_WHEEL &&
          c->action.wheel_delta == -1, "wheel_down delta -1");

    const char *l3 =
        "{\"id\":\"l3\",\"uuid\":\"u-l3\",\"type\":\"button\","
        "\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
        "\"bind\":{\"device\":\"pad0\",\"semantic\":\"left_stick_click\"}}";
    parse_one_control(l3, &cfg, err, sizeof(err));
    c = &cfg.orientations[0].layers[0].controls[0];
    CHECK(cfg.n_orientations == 1 && c->action.kind == ACT_PAD_KEY &&
          c->action.key_code == BTN_THUMBL, "L3 semantic resolves BTN_THUMBL");

    struct bad_case { const char *json; const char *expect; };
    static const struct bad_case bad[] = {
        {"{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
         "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"space\"},\"toggle\":1}",
         "toggle must be a boolean"},
        {"{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"joystick\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.2,\"h\":0.2},"
         "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"wasd\"},\"toggle\":true}",
         "toggle is only valid on button"},
        {"{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
         "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"space\"},\"toggle\":true,\"repeat_ms\":100}",
         "repeat_ms cannot be combined with toggle"},
        {"{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
         "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"space\"},\"repeat_ms\":49}",
         "repeat_ms must be integer 0 or 50..2000"},
        {"{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
         "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"space\"},\"repeat_ms\":2001}",
         "repeat_ms must be integer 0 or 50..2000"},
        {"{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
         "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"space\"},\"follow_mouse\":true}",
         "follow_mouse requires a mouse button control"},
        {"{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
         "\"bind\":{\"device\":\"mouse0\",\"semantic\":\"wheel_up\"},\"follow_mouse\":true}",
         "follow_mouse requires a mouse button control"},
        {"{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
         "\"bind\":{\"device\":\"mouse0\",\"semantic\":\"left_button\"},\"follow_mouse\":true,\"toggle\":true}",
         "follow_mouse cannot be combined with toggle"},
        {"{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
         "\"bind\":{\"device\":\"mouse0\",\"semantic\":\"left_button\"},\"follow_mouse\":true,\"repeat_ms\":100}",
         "follow_mouse cannot be combined with repeat_ms"},
        {"{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"joystick\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.2,\"h\":0.2},"
         "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"wasd\"},\"swipe\":true}",
         "swipe is only valid on button or layer_switch_button"},
        {"{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"touchpad\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.2,\"h\":0.2},"
         "\"bind\":{\"device\":\"mouse0\",\"semantic\":\"touchpad\"},\"swipe\":true}",
         "swipe is only valid on button or layer_switch_button"},
        {"{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"joystick\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.2,\"h\":0.2},"
         "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"wasd\"},\"directions\":[\"w\",\"s\",\"a\"]}",
         "directions must be an array of 4"},
        {"{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
         "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"space\"},\"directions\":[\"w\",\"s\",\"a\",\"d\"]}",
         "directions requires keyboard semantic wasd"},
        {"{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"joystick\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.2,\"h\":0.2},"
         "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"wasd\"},\"directions\":[\"w\",\"s\",\"a\",\"bogus\"]}",
         "unknown key 'bogus' in directions"},
        {"{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
         "\"action\":\"exit_session\",\"toggle\":true}",
         "toggle is not supported for this semantic"},
        {"{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
         "\"action\":\"exit_session\",\"repeat_ms\":100}",
         "repeat_ms is not supported for this semantic"},
        {"{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"layer_switch_button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
         "\"target_layer\":\"main\",\"directions\":[\"w\",\"s\",\"a\",\"d\"]}",
         "directions requires keyboard semantic wasd"},
        {"{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
         "\"action\":\"edit_layout\",\"swipe\":true}", "editor commands cannot use swipe"},
        {"{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"layer_switch_button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
         "\"target_layer\":\"main\",\"draggable\":true,\"swipe\":true}", "draggable requires a layer switch without swipe"},
        {"{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
         "\"bind\":{\"device\":\"mouse0\",\"semantic\":\"left_button\"},\"draggable\":true}", "draggable requires a layer switch without swipe"}
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        err[0] = '\0';
        parse_one_control(bad[i].json, &cfg, err, sizeof(err));
        CHECK(cfg.n_orientations == 0 && strstr(err, bad[i].expect) != NULL,
              "reject invalid control behavior case %zu (expected '%s', got '%s')",
              i, bad[i].expect, err);
        t2k_config_free(&cfg);
    }

    const char *edge_ok =
        "{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
        "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"f1\"},\"repeat_ms\":2000}";
    parse_one_control(edge_ok, &cfg, err, sizeof(err));
    CHECK(cfg.n_orientations == 1 &&
          cfg.orientations[0].layers[0].controls[0].repeat_ms == 2000,
          "repeat_ms upper bound 2000 accepted");
    t2k_config_free(&cfg);

    const char *edge_min =
        "{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
        "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"f1\"},\"repeat_ms\":50}";
    parse_one_control(edge_min, &cfg, err, sizeof(err));
    CHECK(cfg.n_orientations == 1 &&
          cfg.orientations[0].layers[0].controls[0].repeat_ms == 50,
          "repeat_ms lower bound 50 accepted");
    t2k_config_free(&cfg);

    const char *edge_zero =
        "{\"id\":\"a\",\"uuid\":\"u\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
        "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"f1\"},\"repeat_ms\":0}";
    parse_one_control(edge_zero, &cfg, err, sizeof(err));
    CHECK(cfg.n_orientations == 1 &&
          cfg.orientations[0].layers[0].controls[0].repeat_ms == 0,
          "repeat_ms 0 accepted");
    t2k_config_free(&cfg);
}

static void test_toggle_and_l3(void)
{
    static struct test_env e;
    env_init(&e, actions_layout_json);
    int mark = e.out.nrec;

    tap(&e, 0, 45, 35, 1000);
    CHECK(e.out.key_ref[KEY_SPACE] == 1, "toggle key latched after tap");
    CHECK(press_count(&e, "toggle_key") == 1, "toggle visual pressed while latched");
    tap(&e, 1, 45, 35, 1100);
    CHECK(e.out.key_ref[KEY_SPACE] == 0, "second tap releases toggle");
    CHECK(press_count(&e, "toggle_key") == 0, "toggle visual cleared after release");
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_SPACE, 1, mark) == 1 &&
          count_rec(&e.out, 0, EV_KEY, KEY_SPACE, 0, mark) == 1,
          "toggle emits one press and one release");

    int l3_mark = e.out.nrec;
    tap(&e, 0, 165, 35, 1200);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_THUMBL, 1, l3_mark) == 1,
          "L3 toggle latches BTN_THUMBL");
    tap(&e, 1, 165, 35, 1300);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_THUMBL, 0, l3_mark) == 1,
          "L3 toggle releases on second tap");
    env_free(&e);
}

static void test_swipe_and_toggle(void)
{
    static struct test_env e;
    env_init(&e, actions_layout_json);
    int mark = e.out.nrec;

    /* toggle + swipe: tap alone must not latch. */
    tap(&e, 0, 285, 35, 2000);
    CHECK(e.out.key_ref[KEY_F1] == 0, "toggle+swipe ignores tap");
    touch_down(&e, 0, 285, 35, 2100);
    touch_move(&e, 0, 285, 100, 2110);
    CHECK(e.out.key_ref[KEY_F1] == 1, "toggle+swipe latches past threshold");
    touch_up(&e, 0, 2120);
    CHECK(e.out.key_ref[KEY_F1] == 1 && press_count(&e, "toggle_swipe") == 1,
          "toggle+swipe stays latched after lift");
    tap(&e, 1, 285, 35, 2200);
    CHECK(e.out.key_ref[KEY_F1] == 1, "toggle+swipe tiny tap does not unlatch");
    touch_down(&e, 1, 285, 35, 2300);
    touch_move(&e, 1, 285, 110, 2310);
    CHECK(e.out.key_ref[KEY_F1] == 0, "toggle+swipe second swipe unlatches");
    touch_up(&e, 1, 2320);

    /* plain swipe key: below threshold does nothing, above triggers hold. */
    touch_down(&e, 2, 405, 35, 2400);
    touch_move(&e, 2, 405, 65, 2410);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_ENTER, 1, mark) == 0,
          "swipe below threshold does not trigger");
    touch_move(&e, 2, 405, 100, 2420);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_ENTER, 1, mark) == 1,
          "swipe past threshold triggers enter");
    touch_up(&e, 2, 2430);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_ENTER, 0, mark) == 1,
          "swipe enter releases on lift");

    /* swipe can cancel before threshold without emitting anything. */
    int cancel_mark = e.out.nrec;
    touch_down(&e, 3, 405, 35, 2500);
    touch_move(&e, 3, 405, 55, 2510);
    t2k_input_touch_cancel(&e.in);
    t2k_input_touch_frame(&e.in, 2520);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_ENTER, 1, cancel_mark) == 0 &&
          count_rec(&e.out, 0, EV_KEY, KEY_ENTER, 0, cancel_mark) == 0,
          "canceled pending swipe emits no key");

    /* swipe key + repeat. */
    int sr_mark = e.out.nrec;
    touch_down(&e, 4, 445, 385, 2600);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_F5, 1, sr_mark) == 0,
          "swipe+repeat waits for swipe");
    touch_move(&e, 4, 445, 320, 2610);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_F5, 1, sr_mark) == 1,
          "swipe+repeat triggers after swipe");
    t2k_input_tick(&e.in, 2710);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_F5, 0, sr_mark) == 1 &&
          count_rec(&e.out, 0, EV_KEY, KEY_F5, 1, sr_mark) == 2,
          "swipe+repeat pulses while held");
    touch_up(&e, 4, 2720);
    CHECK(e.out.key_ref[KEY_F5] == 0, "swipe+repeat releases on lift");

    /* swipe layer switch and return. */
    touch_down(&e, 5, 565, 385, 2800);
    CHECK(e.state.current_layer[0] == t2k_config_find_layer(&e.cfg.orientations[0], "main"),
          "swipe layer switch waits before threshold");
    touch_move(&e, 5, 565, 320, 2810);
    CHECK(e.state.current_layer[0] == t2k_config_find_layer(&e.cfg.orientations[0], "gui"),
          "swipe layer switch triggers past threshold");
    touch_up(&e, 5, 2820);
    tap(&e, 6, 45, 250, 2900);
    CHECK(e.state.current_layer[0] == t2k_config_find_layer(&e.cfg.orientations[0], "main"),
          "resume returns to main layer");
    env_free(&e);
}

static void test_hold_and_hide(void)
{
    static struct test_env e;
    env_init(&e, actions_layout_json);
    int mark = e.out.nrec;
    touch_down(&e, 0, 325, 385, 1000);
    t2k_input_tick(&e.in, 1500);
    t2k_input_tick(&e.in, 4000);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_LEFTSHIFT, 1, mark) == 1 &&
          count_rec(&e.out, 0, EV_KEY, KEY_LEFTSHIFT, 0, mark) == 0,
          "holding a plain key never pulses or releases it");
    touch_up(&e, 0, 4001);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_LEFTSHIFT, 0, mark) == 1,
          "a plain key releases exactly once on lift");
    tap(&e, 1, 45, 35, 4100);
    touch_down(&e, 2, 525, 35, 4300);
    CHECK(e.out.key_ref[KEY_SPACE] && e.out.key_ref[KEY_F2], "toggle and repeat active");
    t2k_input_toggle_controls(&e.in);
    CHECK(!e.out.key_ref[KEY_SPACE] && !e.out.key_ref[KEY_F2], "hide clears toggles and repeats");
    mark = e.out.nrec;
    t2k_input_tick(&e.in, 5000);
    touch_up(&e, 2, 5010);
    t2k_input_toggle_controls(&e.in);
    t2k_input_tick(&e.in, 6000);
    CHECK(!count_rec(&e.out, 0, EV_KEY, KEY_F2, 1, mark) && !e.out.key_ref[KEY_SPACE],
          "showing controls never restarts old actions");
    env_free(&e);
}

static void test_repeat(void)
{
    static struct test_env e;
    env_init(&e, actions_layout_json);
    int mark = e.out.nrec;

    touch_down(&e, 0, 525, 35, 3000);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_F2, 1, mark) == 1,
          "repeat key initial press");
    uint64_t next = t2k_input_tick(&e.in, 3099);
    CHECK(next == 3100 && count_rec(&e.out, 0, EV_KEY, KEY_F2, 0, mark) == 0,
          "repeat key waits for interval");
    t2k_input_tick(&e.in, 3100);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_F2, 0, mark) == 1 &&
          count_rec(&e.out, 0, EV_KEY, KEY_F2, 1, mark) == 2,
          "repeat key pulses at interval");
    CHECK(press_count(&e, "repeat_key") == 1, "visual press stays stable during repeat");
    t2k_input_tick(&e.in, 3200);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_F2, 0, mark) == 2 &&
          count_rec(&e.out, 0, EV_KEY, KEY_F2, 1, mark) == 3,
          "repeat key pulses again");
    touch_up(&e, 0, 3250);
    CHECK(e.out.key_ref[KEY_F2] == 0 &&
          count_rec(&e.out, 0, EV_KEY, KEY_F2, 0, mark) == 3,
          "repeat key single release on lift");

    int pad_mark = e.out.nrec;
    touch_down(&e, 0, 645, 35, 4000);
    t2k_input_tick(&e.in, 4100);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 1, pad_mark) == 2 &&
          count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 0, pad_mark) == 1,
          "repeat pad button pulses");
    touch_up(&e, 0, 4150);
    CHECK(count_rec(&e.out, 1, EV_KEY, BTN_SOUTH, 0, pad_mark) == 2,
          "repeat pad final release");

    int combo_mark = e.out.nrec;
    touch_down(&e, 0, 845, 200, 5000);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_LEFTALT, 1, combo_mark) == 1,
          "combo repeat starts first key");
    uint64_t due = t2k_input_tick(&e.in, 5030);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_X, 1, combo_mark) == 1,
          "combo repeat completes chord");
    CHECK(due == 5130, "combo repeat schedules next cycle at +repeat_ms (got %llu)",
          (unsigned long long)due);
    t2k_input_tick(&e.in, 5130);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_X, 0, combo_mark) == 1 &&
          count_rec(&e.out, 0, EV_KEY, KEY_LEFTALT, 0, combo_mark) == 1 &&
          count_rec(&e.out, 0, EV_KEY, KEY_LEFTALT, 1, combo_mark) == 2,
          "combo repeat releases chord and restarts");
    t2k_input_tick(&e.in, 5160);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_X, 1, combo_mark) == 2,
          "combo repeat second cycle presses second key");
    touch_up(&e, 0, 5200);
    CHECK(e.out.key_ref[KEY_LEFTALT] == 0 && e.out.key_ref[KEY_X] == 0,
          "combo repeat releases all keys on lift");
    env_free(&e);
}

static void test_combo_toggle(void)
{
    static struct test_env e;
    env_init(&e, actions_layout_json);
    int mark = e.out.nrec;

    touch_down(&e, 0, 725, 200, 6000);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_LEFTCTRL, 1, mark) == 1,
          "combo toggle presses first key");
    t2k_input_tick(&e.in, 6030);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_C, 1, mark) == 1,
          "combo toggle advances to second key");
    touch_up(&e, 0, 6040);
    CHECK(e.out.key_ref[KEY_LEFTCTRL] == 1 && e.out.key_ref[KEY_C] == 1,
          "combo toggle keeps chord held after lift");
    CHECK(press_count(&e, "combo_toggle") == 1, "combo toggle visual stays pressed");

    int rel = e.out.nrec;
    touch_down(&e, 1, 725, 200, 6100);
    CHECK(e.out.key_ref[KEY_LEFTCTRL] == 0 && e.out.key_ref[KEY_C] == 0,
          "second tap releases latched combo");
    int c0 = find_rec_index(&e.out, 0, EV_KEY, KEY_C, 0, rel);
    int ctrl0 = find_rec_index(&e.out, 0, EV_KEY, KEY_LEFTCTRL, 0, rel);
    CHECK(c0 >= 0 && ctrl0 >= 0 && c0 < ctrl0,
          "latched combo releases in reverse order");
    touch_up(&e, 1, 6110);

    /* focus loss must release a fully latched combo. */
    tap(&e, 0, 725, 200, 6200);
    t2k_input_tick(&e.in, 6230);
    CHECK(e.out.key_ref[KEY_LEFTCTRL] == 1 && e.out.key_ref[KEY_C] == 1,
          "combo toggle re-latches before focus loss");
    t2k_input_release_controls(&e.in);
    CHECK(e.out.key_ref[KEY_LEFTCTRL] == 0 && e.out.key_ref[KEY_C] == 0,
          "focus loss releases latched combo keys");
    env_free(&e);
}

static void test_wheel(void)
{
    static struct test_env e;
    env_init(&e, actions_layout_json);
    struct msg_list ml;
    int out_mark = e.out.nrec;

    touch_down(&e, 0, 885, 35, 7000);
    drain_msgs(&e, &ml);
    CHECK(ml.n == 1 && ml.m[0].type == TE_MSG_MOUSE_WHEEL &&
          ml.m[0].x == REL_WHEEL && ml.m[0].value == 1,
          "wheel_up sends REL_WHEEL +1");
    t2k_input_tick(&e.in, 7099);
    drain_msgs(&e, &ml);
    CHECK(ml.n == 0, "wheel repeat waits for repeat_ms");
    t2k_input_tick(&e.in, 7100);
    drain_msgs(&e, &ml);
    CHECK(ml.n == 1 && ml.m[0].type == TE_MSG_MOUSE_WHEEL &&
          ml.m[0].value == 1, "wheel repeat emits another +1 tick");
    touch_up(&e, 0, 7150);
    t2k_input_tick(&e.in, 7300);
    drain_msgs(&e, &ml);
    CHECK(ml.n == 0, "wheel repeat stops on lift");

    touch_down(&e, 0, 45, 105, 7400);
    drain_msgs(&e, &ml);
    CHECK(ml.n == 1 && ml.m[0].type == TE_MSG_MOUSE_WHEEL &&
          ml.m[0].value == -1, "wheel_down sends REL_WHEEL -1");
    t2k_input_tick(&e.in, 9500);
    drain_msgs(&e, &ml);
    CHECK(ml.n == 0, "single wheel stays at one tick during a long hold");
    touch_up(&e, 0, 9510);
    drain_msgs(&e, &ml);
    CHECK(count_rec(&e.out, 2, EV_KEY, BTN_LEFT, 1, out_mark) == 0 &&
          count_rec(&e.out, 2, EV_KEY, BTN_RIGHT, 1, out_mark) == 0 &&
          count_rec(&e.out, 2, EV_KEY, BTN_MIDDLE, 1, out_mark) == 0,
          "wheel does not press mouse buttons");

    CHECK(ml.n == 0, "single wheel release sends no extra tick");
    /* swipe + wheel: no tick before threshold, one tick after crossing. */
    touch_down(&e, 0, 685, 385, 9600);
    drain_msgs(&e, &ml);
    CHECK(ml.n == 0, "swipe+wheel waits before threshold");
    touch_move(&e, 0, 685, 320, 9610);
    drain_msgs(&e, &ml);
    CHECK(ml.n == 1 && ml.m[0].type == TE_MSG_MOUSE_WHEEL &&
          ml.m[0].value == 1, "swipe+wheel emits after swipe threshold");
    touch_up(&e, 0, 9620);
    env_free(&e);
}

static void test_follow_mouse(void)
{
    static struct test_env e;
    env_init(&e, actions_layout_json);
    struct msg_list ml;
    int mark = e.out.nrec;

    touch_down(&e, 0, 765, 35, 8000);
    drain_msgs(&e, &ml);
    CHECK(ml.n == 1 && ml.m[0].type == TE_MSG_SLOT_DOWN &&
          (ml.m[0].value & (TE_NO_SINGLE | TE_NO_TWO_FINGER | TE_NO_TAP_DRAG)) ==
          (TE_NO_SINGLE | TE_NO_TWO_FINGER | TE_NO_TAP_DRAG),
          "follow_mouse starts worker slot with all tap flags disabled");
    CHECK(count_rec(&e.out, 2, EV_KEY, BTN_LEFT, 1, mark) == 1,
          "follow_mouse presses mouse button");
    int slot = ml.n ? ml.m[0].slot : -1;

    touch_move(&e, 0, 900, 400, 8010);
    drain_msgs(&e, &ml);
    CHECK(ml.n == 1 && ml.m[0].type == TE_MSG_SLOT_MOVE &&
          ml.m[0].slot == slot && ml.m[0].x == 900 && ml.m[0].y == 400,
          "follow_mouse keeps worker relative move outside control");
    CHECK(count_rec(&e.out, 2, EV_KEY, BTN_LEFT, 0, mark) == 0,
          "follow_mouse button remains held while sliding");
    touch_move(&e, 0, 930, 420, 8020);
    drain_msgs(&e, &ml);
    CHECK(ml.n == 1 && ml.m[0].type == TE_MSG_SLOT_MOVE &&
          ml.m[0].slot == slot, "follow_mouse emits subsequent relative move");

    touch_up(&e, 0, 8030);
    drain_msgs(&e, &ml);
    CHECK(ml.n == 1 && ml.m[0].type == TE_MSG_SLOT_UP && ml.m[0].slot == slot,
          "follow_mouse sends slot up");
    CHECK(count_rec(&e.out, 2, EV_KEY, BTN_LEFT, 0, mark) == 1,
          "follow_mouse releases mouse button on lift");

    /* cancel releases both the button and worker slot. */
    int cancel_mark = e.out.nrec;
    touch_down(&e, 0, 765, 35, 8100);
    touch_move(&e, 0, 850, 150, 8110);
    drain_msgs(&e, &ml);
    int down_slot = ml.n ? ml.m[0].slot : -1;
    t2k_input_touch_cancel(&e.in);
    t2k_input_touch_frame(&e.in, 8120);
    drain_msgs(&e, &ml);
    CHECK(count_msg(&ml, TE_MSG_SLOT_CANCEL) == 1,
          "follow_mouse cancel sends slot cancel");
    CHECK(count_rec(&e.out, 2, EV_KEY, BTN_LEFT, 0, cancel_mark) == 1,
          "follow_mouse cancel releases mouse button");
    (void)down_slot;

    /* focus loss cancels the relative slot and releases the held mouse button. */
    int blur_mark = e.out.nrec;
    touch_down(&e, 0, 765, 35, 8150);
    drain_msgs(&e, &ml);
    t2k_input_release_controls(&e.in);
    drain_msgs(&e, &ml);
    CHECK(count_msg(&ml, TE_MSG_SLOT_CANCEL) == 1,
          "follow_mouse focus loss cancels worker slot");
    CHECK(count_rec(&e.out, 2, EV_KEY, BTN_LEFT, 0, blur_mark) == 1,
          "follow_mouse focus loss releases mouse button");

    /* swipe + follow_mouse crosses threshold before pressing. */
    int sw_mark = e.out.nrec;
    touch_down(&e, 0, 685, 105, 8200);
    drain_msgs(&e, &ml);
    CHECK(ml.n == 0 && count_rec(&e.out, 2, EV_KEY, BTN_MIDDLE, 1, sw_mark) == 0,
          "swipe+follow_mouse waits before threshold");
    touch_move(&e, 0, 685, 40, 8210);
    drain_msgs(&e, &ml);
    CHECK(ml.n == 1 && ml.m[0].type == TE_MSG_SLOT_DOWN &&
          count_rec(&e.out, 2, EV_KEY, BTN_MIDDLE, 1, sw_mark) == 1,
          "swipe+follow_mouse starts after threshold");
    touch_move(&e, 0, 720, 30, 8220);
    drain_msgs(&e, &ml);
    CHECK(ml.n == 1 && ml.m[0].type == TE_MSG_SLOT_MOVE,
          "swipe+follow_mouse then moves relatively");
    touch_up(&e, 0, 8230);
    CHECK(count_rec(&e.out, 2, EV_KEY, BTN_MIDDLE, 0, sw_mark) == 1,
          "swipe+follow_mouse releases on lift");
    env_free(&e);
}

static void test_wasd_directions(void)
{
    static struct test_env e;
    env_init(&e, actions_layout_json);

    /* joystick + wasd default W/A/S/D */
    touch_down(&e, 0, 95, 250, 9000);
    touch_move(&e, 0, 95, 150, 9010);
    CHECK(e.out.key_ref[KEY_W] == 1, "wasd joystick up presses W");
    touch_move(&e, 0, 175, 250, 9020);
    CHECK(e.out.key_ref[KEY_D] == 1 && e.out.key_ref[KEY_W] == 0,
          "wasd joystick right switches W to D");
    touch_move(&e, 0, 95, 350, 9030);
    CHECK(e.out.key_ref[KEY_S] == 1 && e.out.key_ref[KEY_D] == 0,
          "wasd joystick down switches D to S");
    touch_move(&e, 0, 95, 250, 9040);
    CHECK(e.out.key_ref[KEY_S] == 0, "wasd joystick center releases keys");
    touch_up(&e, 0, 9050);

    /* Diagonals hold both direction keys at once: WA, AS, SD, WD. */
    touch_down(&e, 0, 95, 250, 9060);
    touch_move(&e, 0, 25, 180, 9062);
    CHECK(e.out.key_ref[KEY_W] == 1 && e.out.key_ref[KEY_A] == 1 &&
          e.out.key_ref[KEY_S] == 0 && e.out.key_ref[KEY_D] == 0,
          "wasd joystick up-left holds W+A");
    touch_move(&e, 0, 25, 320, 9064);
    CHECK(e.out.key_ref[KEY_A] == 1 && e.out.key_ref[KEY_S] == 1 &&
          e.out.key_ref[KEY_W] == 0 && e.out.key_ref[KEY_D] == 0,
          "wasd joystick down-left holds A+S");
    touch_move(&e, 0, 165, 320, 9066);
    CHECK(e.out.key_ref[KEY_S] == 1 && e.out.key_ref[KEY_D] == 1 &&
          e.out.key_ref[KEY_A] == 0 && e.out.key_ref[KEY_W] == 0,
          "wasd joystick down-right holds S+D");
    touch_move(&e, 0, 165, 180, 9068);
    CHECK(e.out.key_ref[KEY_D] == 1 && e.out.key_ref[KEY_W] == 1 &&
          e.out.key_ref[KEY_S] == 0 && e.out.key_ref[KEY_A] == 0,
          "wasd joystick up-right holds W+D");
    touch_up(&e, 0, 9070);
    CHECK(e.out.key_ref[KEY_W] == 0 && e.out.key_ref[KEY_A] == 0 &&
          e.out.key_ref[KEY_S] == 0 && e.out.key_ref[KEY_D] == 0,
          "wasd joystick diagonal lift releases both keys");

    /* dpad + wasd with custom directions up/down/left/right */
    touch_down(&e, 0, 425, 250, 9100);
    touch_move(&e, 0, 425, 150, 9110);
    CHECK(e.out.key_ref[KEY_UP] == 1, "wasd dpad custom up presses KEY_UP");
    touch_move(&e, 0, 325, 250, 9120);
    CHECK(e.out.key_ref[KEY_LEFT] == 1 && e.out.key_ref[KEY_UP] == 0,
          "wasd dpad custom left switches to KEY_LEFT");
    touch_move(&e, 0, 525, 250, 9130);
    CHECK(e.out.key_ref[KEY_RIGHT] == 1 && e.out.key_ref[KEY_LEFT] == 0,
          "wasd dpad custom right switches to KEY_RIGHT");
    touch_move(&e, 0, 425, 350, 9140);
    CHECK(e.out.key_ref[KEY_DOWN] == 1 && e.out.key_ref[KEY_RIGHT] == 0,
          "wasd dpad custom down switches to KEY_DOWN");
    touch_up(&e, 0, 9150);
    CHECK(e.out.key_ref[KEY_DOWN] == 0, "wasd dpad lift releases KEY_DOWN");

    /* existing shared-key refcount behavior remains intact. */
    t2k_outputs_key_press(&e.out, KEY_W);
    touch_down(&e, 0, 95, 250, 9200);
    touch_move(&e, 0, 95, 150, 9210);
    CHECK(e.out.key_ref[KEY_W] == 2, "shared W key refcount increments");
    touch_up(&e, 0, 9220);
    CHECK(e.out.key_ref[KEY_W] == 1, "shared W remains held by external ref");
    t2k_outputs_key_release(&e.out, KEY_W);
    env_free(&e);
}

static void test_cancel_blur_hide_layer(void)
{
    static struct test_env e;
    env_init(&e, actions_layout_json);

    /* touch_cancel while latching must not leave the key held. */
    touch_down(&e, 0, 45, 35, 10000);
    CHECK(e.out.key_ref[KEY_SPACE] == 1, "toggle latches before cancel");
    t2k_input_touch_cancel(&e.in);
    t2k_input_touch_frame(&e.in, 10010);
    CHECK(e.out.key_ref[KEY_SPACE] == 0 && press_count(&e, "toggle_key") == 0,
          "touch_cancel clears latched toggle");

    /* cancel of an unrelated touch clears latches too. */
    tap(&e, 0, 45, 35, 10100);
    CHECK(e.out.key_ref[KEY_SPACE] == 1, "toggle latched before unrelated cancel");
    touch_down(&e, 1, 325, 385, 10110);
    t2k_input_touch_cancel(&e.in);
    t2k_input_touch_frame(&e.in, 10120);
    CHECK(e.out.key_ref[KEY_SPACE] == 0 && e.out.key_ref[KEY_LEFTSHIFT] == 0,
          "cancel clears unrelated latches and active keys");

    /* focus loss releases latched toggles. */
    tap(&e, 0, 45, 35, 10200);
    CHECK(e.out.key_ref[KEY_SPACE] == 1, "toggle latched before blur");
    t2k_input_release_controls(&e.in);
    CHECK(e.out.key_ref[KEY_SPACE] == 0 && press_count(&e, "toggle_key") == 0,
          "release_controls clears latched toggle");

    tap(&e, 0, 45, 35, 10250);
    CHECK(e.out.key_ref[KEY_SPACE] == 1, "toggle latched before release_all");
    t2k_input_release_all(&e.in);
    CHECK(e.out.key_ref[KEY_SPACE] == 0 && press_count(&e, "toggle_key") == 0,
          "release_all clears latched toggle");

    /* GUI-only toggle hidden when switching to camera mode. */
    tap(&e, 0, 175, 385, 10300);
    CHECK(e.out.key_ref[KEY_F4] == 1, "gui-only toggle latches in GUI mode");
    t2k_input_set_camera(&e.in, true);
    CHECK(e.out.key_ref[KEY_F4] == 0 && press_count(&e, "gui_toggle") == 0,
          "camera switch releases hidden GUI toggle");
    tap(&e, 1, 45, 385, 10400);
    CHECK(e.out.key_ref[KEY_F3] == 1, "camera-only toggle latches in camera mode");
    t2k_input_set_camera(&e.in, false);
    CHECK(e.out.key_ref[KEY_F3] == 0 && press_count(&e, "cam_toggle") == 0,
          "camera switch releases hidden camera toggle");

    /* layer switch releases latches on the hidden layer. */
    tap(&e, 0, 45, 35, 10500);
    CHECK(e.out.key_ref[KEY_SPACE] == 1, "main toggle latched before layer switch");
    touch_down(&e, 1, 935, 190, 10510);
    CHECK(e.state.current_layer[0] == t2k_config_find_layer(&e.cfg.orientations[0], "gui"),
          "menu switches to gui layer");
    CHECK(e.out.key_ref[KEY_SPACE] == 0 && press_count(&e, "toggle_key") == 0,
          "layer switch releases hidden main toggle");
    touch_up(&e, 1, 10520);
    tap(&e, 0, 45, 250, 10530);
    CHECK(e.state.current_layer[0] == t2k_config_find_layer(&e.cfg.orientations[0], "main"),
          "returned to main layer");

    /* resize cancels and releases latched controls. */
    tap(&e, 0, 45, 35, 10600);
    CHECK(e.out.key_ref[KEY_SPACE] == 1, "toggle latched before resize");
    t2k_state_set_screen(&e.state, &e.cfg, 800, 500);
    t2k_input_tick(&e.in, 10610);
    CHECK(e.out.key_ref[KEY_SPACE] == 0 && press_count(&e, "toggle_key") == 0,
          "resize clears latched toggle");
    env_free(&e);
}

static void test_v1_compat_runtime(void)
{
    const char *v1_json =
        "{\"schema\":\"touch2key.layout\",\"version\":1,"
        "\"controllers\":["
        "{\"id\":\"kbd0\",\"type\":\"keyboard\",\"backend\":\"uinput\"},"
        "{\"id\":\"mouse0\",\"type\":\"mouse\",\"backend\":\"touchpad-worker\"}],"
        "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\",\"uuid\":\"v1-main\","
        "\"visible_when\":\"always\",\"controls\":["
        "{\"id\":\"space\",\"uuid\":\"v1-u1\",\"type\":\"button\",\"rect\":{\"x\":0.1,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
        "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"space\"}},"
        "{\"id\":\"ml\",\"uuid\":\"v1-u2\",\"type\":\"button\",\"rect\":{\"x\":0.3,\"y\":0.1,\"w\":0.1,\"h\":0.1},"
        "\"bind\":{\"device\":\"mouse0\",\"semantic\":\"left_button\"}},"
        "{\"id\":\"move\",\"uuid\":\"v1-u3\",\"type\":\"joystick\",\"rect\":{\"x\":0.1,\"y\":0.4,\"w\":0.3,\"h\":0.3},"
        "\"bind\":{\"device\":\"kbd0\",\"semantic\":\"wasd\"}}"
        "]}]}}}";
    static struct test_env e;
    env_init(&e, v1_json);
    int mark = e.out.nrec;
    tap(&e, 0, 125, 75, 11000);
    CHECK(count_rec(&e.out, 0, EV_KEY, KEY_SPACE, 1, mark) == 1 &&
          count_rec(&e.out, 0, EV_KEY, KEY_SPACE, 0, mark) == 1,
          "v1 button still presses on down and releases on up");
    tap(&e, 1, 325, 75, 11100);
    CHECK(count_rec(&e.out, 2, EV_KEY, BTN_LEFT, 1, mark) == 1 &&
          count_rec(&e.out, 2, EV_KEY, BTN_LEFT, 0, mark) == 1,
          "v1 mouse button still works");
    touch_down(&e, 2, 125, 300, 11200);
    touch_move(&e, 2, 125, 220, 11210);
    CHECK(e.out.key_ref[KEY_W] == 1, "v1 wasd joystick default direction works");
    touch_up(&e, 2, 11220);
    CHECK(e.out.key_ref[KEY_W] == 0, "v1 wasd releases on lift");
    env_free(&e);
}

static void parse_pad_layout(const char *controllers, struct t2k_config *cfg)
{
    char buf[4096];
    char err[512] = "";
    snprintf(buf, sizeof(buf),
             "{\"schema\":\"touch2key.layout\",\"version\":1,"
             "\"controllers\":[%s],"
             "\"orientations\":{\"landscape\":{\"layers\":[{\"id\":\"main\","
             "\"uuid\":\"m\",\"visible_when\":\"always\",\"controls\":[]}]}}}",
             controllers);
    memset(cfg, 0, sizeof(*cfg));
    CHECK(t2k_config_parse(buf, cfg, err, sizeof(err)) == 0,
          "parse pad layout: %s", err);
}

static void test_outputs_reconfigure_record_only(void)
{
    static struct t2k_config cfg[6];
    static struct t2k_outputs out;
    static struct t2k_outputs snap;
    static struct t2k_outputs closed;
    struct t2k_worker worker;
    memset(&worker, 0, sizeof(worker));
    worker.fd = -1;
    worker.pid = -1;
    char err[512] = "";

    parse_pad_layout(
        "{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"uinput\",\"primary\":true},"
        "{\"id\":\"pad1\",\"type\":\"ps4\",\"backend\":\"usbip\",\"experimental\":true}",
        &cfg[0]);
    parse_pad_layout(
        "{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"uinput\",\"primary\":true},"
        "{\"id\":\"pad1\",\"type\":\"ps4\",\"backend\":\"usbip\",\"experimental\":true},"
        "{\"id\":\"pad2\",\"type\":\"switch\",\"backend\":\"usbip\",\"experimental\":true}",
        &cfg[1]);
    parse_pad_layout(
        "{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"uinput\",\"primary\":true},"
        "{\"id\":\"pad1\",\"type\":\"switch\",\"backend\":\"usbip\",\"experimental\":true}",
        &cfg[2]);
    parse_pad_layout(
        "{\"id\":\"pad0\",\"type\":\"xbox\",\"backend\":\"usbip\",\"primary\":true},"
        "{\"id\":\"pad1\",\"type\":\"switch\",\"backend\":\"usbip\",\"experimental\":true}",
        &cfg[3]);
    parse_pad_layout(
        "{\"id\":\"kbd0\",\"type\":\"keyboard\",\"backend\":\"uinput\"}",
        &cfg[4]);

    memset(&out, 0, sizeof(out));
    CHECK(t2k_outputs_open_cfg(&out, &cfg[0], &worker, true,
                               err, sizeof(err)) == 0,
          "open record-only outputs for reconfigure: %s", err);
    CHECK(out.cfg == &cfg[0] && out.worker == &worker && out.record_only &&
          out.opened && out.n_pads == 2,
          "reconfigure setup metadata");
    CHECK(out.pads[0].backend == T2K_PAD_BACKEND_UINPUT &&
          strcmp(out.pads[0].type, "xbox") == 0 &&
          out.pads[1].backend == T2K_PAD_BACKEND_USBIP &&
          strcmp(out.pads[1].type, "ps4") == 0,
          "reconfigure setup pad metadata");

    out.pads[0].rumble_updates = 111;
    out.pads[0].key_ref[BTN_SOUTH] = 3;
    out.pads[1].rumble_updates = 222;
    out.pads[1].key_ref[BTN_EAST] = 4;
    out.key_ref[KEY_SPACE] = 5;
    out.mouse_ref[0] = 6;
    out.kbd_fd = 777;
    out.errors = 9;
    out.rec[0].code = 123;
    out.nrec = 1;

    err[0] = '\0';
    CHECK(t2k_outputs_reconfigure(&out, &cfg[0], err, sizeof(err)) == 0,
          "no-op reconfigure succeeds: %s", err);
    CHECK(out.cfg == &cfg[0] && out.worker == &worker && out.n_pads == 2 &&
          out.pads[0].rumble_updates == 111 &&
          out.pads[0].key_ref[BTN_SOUTH] == 3 &&
          out.pads[1].rumble_updates == 222 &&
          out.pads[1].key_ref[BTN_EAST] == 4,
          "unchanged pads preserved across reconfigure");
    CHECK(out.kbd_fd == 777 && out.key_ref[KEY_SPACE] == 5 &&
          out.mouse_ref[0] == 6 && out.errors == 9 && out.nrec == 1 &&
          out.rec[0].code == 123,
          "reconfigure leaves keyboard mouse worker and records untouched");

    CHECK(t2k_outputs_reconfigure(&out, &cfg[1], err, sizeof(err)) == 0,
          "add-pad reconfigure succeeds: %s", err);
    CHECK(out.n_pads == 3 && out.cfg == &cfg[0] &&
          out.pads[0].rumble_updates == 111 &&
          out.pads[1].rumble_updates == 222 &&
          out.pads[2].backend == T2K_PAD_BACKEND_USBIP &&
          strcmp(out.pads[2].type, "switch") == 0 &&
          strcmp(out.pads[2].backend_name, "usbip") == 0 &&
          out.pads[2].pad_fd == -1 && out.pads[2].helper_pid == -1,
          "added pad keeps existing pads and initializes new pad");
    out.pads[2].rumble_updates = 333;
    out.pads[2].key_ref[BTN_NORTH] = 7;

    CHECK(t2k_outputs_reconfigure(&out, &cfg[2], err, sizeof(err)) == 0,
          "remove/compact reconfigure succeeds: %s", err);
    CHECK(out.n_pads == 2 && out.pads[0].rumble_updates == 111 &&
          out.pads[1].backend == T2K_PAD_BACKEND_USBIP &&
          strcmp(out.pads[1].type, "switch") == 0 &&
          out.pads[1].rumble_updates == 333 &&
          out.pads[1].key_ref[BTN_NORTH] == 7 &&
          out.pads[2].backend == T2K_PAD_BACKEND_NONE &&
          out.pads[2].pad_fd == -1,
          "surviving pad reused across slot compaction");

    CHECK(t2k_outputs_reconfigure(&out, &cfg[3], err, sizeof(err)) == 0,
          "replace pad0 backend reconfigure succeeds: %s", err);
    CHECK(out.n_pads == 2 && out.pads[0].backend == T2K_PAD_BACKEND_USBIP &&
          strcmp(out.pads[0].type, "xbox") == 0 &&
          out.pads[0].rumble_updates == 0 &&
          out.pads[0].key_ref[BTN_SOUTH] == 0 &&
          out.pads[1].rumble_updates == 333 &&
          out.pads[1].key_ref[BTN_NORTH] == 7,
          "changed pad replaced while unchanged pad preserved");

    out.pads[0].rumble_updates = 555;
    out.pads[1].dead = true;
    out.pads[1].rumble_updates = 444;
    CHECK(t2k_outputs_reconfigure(&out, &cfg[3], err, sizeof(err)) == 0,
          "dead pad replacement reconfigure succeeds: %s", err);
    CHECK(out.pads[0].rumble_updates == 555 &&
          out.pads[1].rumble_updates == 0 && !out.pads[1].dead &&
          out.pads[1].backend == T2K_PAD_BACKEND_USBIP &&
          strcmp(out.pads[1].type, "switch") == 0,
          "dead pad recreated while healthy pad kept");

    snap = out;
    err[0] = '\0';
    CHECK(t2k_outputs_reconfigure(&out, NULL, err, sizeof(err)) < 0 &&
          strstr(err, "missing config") != NULL,
          "reconfigure NULL config rejected (%s)", err);
    CHECK(out.n_pads == snap.n_pads && out.cfg == snap.cfg &&
          out.worker == snap.worker && out.pad_fd == snap.pad_fd &&
          memcmp(out.pads, snap.pads, sizeof(out.pads)) == 0 &&
          memcmp(out.key_ref, snap.key_ref, sizeof(out.key_ref)) == 0 &&
          memcmp(out.mouse_ref, snap.mouse_ref, sizeof(out.mouse_ref)) == 0 &&
          out.kbd_fd == snap.kbd_fd && out.nrec == snap.nrec &&
          out.errors == snap.errors,
          "failed reconfigure leaves outputs unchanged");

    cfg[5] = cfg[3];
    strcpy(cfg[5].controllers[0].type, "ps4");
    strcpy(cfg[5].controllers[0].backend, "uinput");
    err[0] = '\0';
    CHECK(t2k_outputs_reconfigure(&out, &cfg[5], err, sizeof(err)) < 0 &&
          strstr(err, "requires usbip backend") != NULL,
          "reconfigure rejects non-xbox uinput pad (%s)", err);
    CHECK(out.n_pads == snap.n_pads &&
          memcmp(out.pads, snap.pads, sizeof(out.pads)) == 0,
          "invalid uinput pad preserves original pads");

    cfg[5] = cfg[3];
    cfg[5].controllers[0].pad_index = 1;
    err[0] = '\0';
    CHECK(t2k_outputs_reconfigure(&out, &cfg[5], err, sizeof(err)) < 0 &&
          strstr(err, "duplicate gamepad pad_index") != NULL,
          "reconfigure rejects duplicate pad_index (%s)", err);
    CHECK(memcmp(out.pads, snap.pads, sizeof(out.pads)) == 0,
          "duplicate pad_index preserves original pads");

    cfg[5] = cfg[3];
    strcpy(cfg[5].controllers[1].backend, "bogus");
    err[0] = '\0';
    CHECK(t2k_outputs_reconfigure(&out, &cfg[5], err, sizeof(err)) < 0 &&
          strstr(err, "unsupported gamepad backend") != NULL,
          "reconfigure rejects unknown backend (%s)", err);
    CHECK(memcmp(out.pads, snap.pads, sizeof(out.pads)) == 0,
          "unknown backend preserves original pads");

    memset(&closed, 0, sizeof(closed));
    err[0] = '\0';
    CHECK(t2k_outputs_reconfigure(&closed, &cfg[3], err, sizeof(err)) < 0 &&
          strstr(err, "not open") != NULL,
          "reconfigure requires open outputs (%s)", err);
    CHECK(closed.n_pads == 0 && closed.cfg == NULL,
          "reconfigure on closed outputs leaves it untouched");

    CHECK(t2k_outputs_reconfigure(&out, &cfg[4], err, sizeof(err)) == 0,
          "removing all pads succeeds: %s", err);
    CHECK(out.n_pads == 0 && out.pad_fd == -1 &&
          out.pads[0].backend == T2K_PAD_BACKEND_NONE &&
          out.pads[1].backend == T2K_PAD_BACKEND_NONE &&
          out.cfg == &cfg[0] && out.worker == &worker &&
          out.kbd_fd == 777 && out.key_ref[KEY_SPACE] == 5 &&
          out.mouse_ref[0] == 6,
          "removing all pads keeps keyboard mouse worker and cfg pointer");
    t2k_outputs_close(&out);
    CHECK(!out.opened, "record-only outputs close after reconfigure");
    for (int i = 0; i < 6; i++)
        t2k_config_free(&cfg[i]);
}

int main(void)
{
    test_config_and_semantics();
    test_toggle_and_l3();
    test_swipe_and_toggle();
    test_hold_and_hide();
    test_repeat();
    test_combo_toggle();
    test_wheel();
    test_follow_mouse();
    test_wasd_directions();
    test_cancel_blur_hide_layer();
    test_v1_compat_runtime();
    test_outputs_reconfigure_record_only();

    if (g_failures) {
        fprintf(stderr, "%s: %d/%d checks failed\n", "test_actions", g_failures, g_checks);
        return 1;
    }
    printf("test_actions: %d checks passed\n", g_checks);
    return 0;
}
