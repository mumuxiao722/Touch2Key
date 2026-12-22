#!/usr/bin/env python3
"""Real output checks in a headless Sway session with a synthetic screen."""
import json
import signal
import subprocess
import time
from input_options import OptionsSession, ROOT, DEFAULT_LAYOUT, check, tap


def run():
    outputs = json.loads(subprocess.check_output(["swaymsg", "-rt", "get_outputs"]))
    assert [o["name"] for o in outputs if o["active"]] == ["HEADLESS-1"]
    layout = json.loads((ROOT / DEFAULT_LAYOUT).read_text())
    controls = layout["orientations"]["landscape"]["layers"][0]["controls"]
    for i, (key, flags) in enumerate([
        ("left_button", {"follow_mouse": True}),
        ("right_button", {"toggle": True}),
        ("left_button", {"swipe": True, "deadzone": 0.03}),
        ("wheel_up", {}),
        ("wheel_down", {"repeat_ms": 100}),
    ]):
        controls.append(dict(id=f"test{i}", uuid=f"actions-live-{i}", type="button",
                             rect=dict(x=.2 + i*.12, y=.3, w=.13, h=.10),
                             bind=dict(device="mouse0", semantic=key), **flags))
    s = OptionsSession("touchscreen_blocked", {
        "orientations": layout["orientations"],
        "touchscreens": [{"device": "touch2key Test Touchscreen", "output": "HEADLESS-1"}]})
    try:
        check(s, "drag starts pressed", ["down 0 .24 .35"], "L")
        start = s.mark()
        check(s, "motion keeps button held",
              ["move 0 .26 .36", "nap 60", "move 0 .30 .37", "nap 60", "move 0 .34 .38"], "")
        assert any(" MOTION " in line for line in s.read_all_lines()[start:])
        check(s, "drag ends once", ["up 0"], "l")
        check(s, "latch remains down", tap(.36, .35), "R")
        check(s, "second tap unlatches", tap(.36, .35), "r")
        check(s, "swipe ignores taps", tap(.48, .35), "")
        check(s, "swipe fires once", ["down 0 .48 .35", "nap 65",
              "move 0 .51 .35", "nap 85", "up 0"], "Ll")
        for x, repeat in ((.6, False), (.72, True)):
            start = s.mark()
            s.send_touch(tap(x, .35, 470), extra_wait=.28)
            axes = [l for l in s.read_all_lines()[start:] if " AXIS " in l]
            assert (4 <= len(axes) <= 5 if repeat else len(axes) == 1), axes
            assert all(("value=-" in l) != repeat for l in axes), axes
            start = s.mark()
            time.sleep(.2)
            assert not any(" AXIS " in l for l in s.read_all_lines()[start:])
            print("PASS wheel", "repeat" if repeat else "once", len(axes))
        # Replacing a file must release a latched output before its old
        # control table is retired. Invalid revisions must never cancel it.
        check(s, "latch before live edit", tap(.36, .35), "R")
        path = s.dir / "layout.json"
        cfg = json.loads(path.read_text())

        def wait_for_log(start, token):
            for _ in range(80):
                log = s.outer_log.read_text()[start:]
                if token in log:
                    return
                assert s.proc.poll() is None, log[-600:]
                time.sleep(.025)
            raise AssertionError((token, log[-600:]))

        mark = s.mark()
        log_start = len(s.outer_log.read_text())
        path.write_text("{")
        wait_for_log(log_start, "live reload rejected")
        log_start = len(s.outer_log.read_text())
        path.write_text(json.dumps(dict(cfg, touchscreens=[])))
        wait_for_log(log_start, "live reload rejected")
        assert not any("BUTTON " in l for l in s.read_all_lines()[mark:])
        print("PASS rejected partial write and device change without releasing latch")

        button = cfg["orientations"]["landscape"]["layers"][0]["controls"][-4]
        assert button["id"] == "test1"
        button.pop("toggle")
        button["bind"]["semantic"] = "left_button"
        log_start = len(s.outer_log.read_text())
        tmp = path.with_suffix(".tmp")
        tmp.write_text(json.dumps(cfg))
        tmp.replace(path)
        wait_for_log(log_start, "layout applied")
        time.sleep(.15)
        assert any("BUTTON b=0x111 state=up" in line for line in s.read_all_lines()[mark:])
        check(s, "atomic reload releases latch and updates binding", tap(.36, .35), "Ll")

        for mode in ("touchscreen", "touchpad", "touchscreen_blocked"):
            log_start = len(s.outer_log.read_text())
            # Headless Sway has no wl_touch device. Keep the test screen on
            # libinput through the switch, without mapping any gesture.
            cfg["gestures"] = {"enabled": True}
            cfg["touch_mode"] = mode
            path.write_text(json.dumps(cfg))
            if mode == "touchpad":
                s.proc.send_signal(signal.SIGHUP)
            wait_for_log(log_start, "layout applied touch_mode=" + mode)
            time.sleep(.25)
            check(s, "hot switch " + mode, tap(.45, .52),
                  "" if mode == "touchscreen_blocked" else "Ll", .36)
        assert s.outer_log.read_text().count("GAME_SPAWNED pid=") == 1
    finally:
        s.cleanup()


if __name__ == "__main__":
    run()
