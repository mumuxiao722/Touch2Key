#!/usr/bin/env python3
"""Focused native Sway checks for optional input settings. Requires the X11 probe."""
import json
import re
import subprocess
import sys
import time
from pathlib import Path

from regression import Session, DEFAULT_LAYOUT, default_template_target

ROOT = Path(__file__).resolve().parents[1]


class OptionsSession(Session):
    def __init__(self, mode, options, camera=False):
        self.options = options
        super().__init__(ROOT, mode, "x11", compositor="native", camera=camera,
                         camera_ms=3400, flat=not camera)
        print("logs", self.dir, flush=True)

    # These scenarios only need touch input. Avoid moving the desktop mouse
    # or creating a synthetic mouse in a separate headless Sway session.
    def start_mouse(self):
        pass

    def park_outer_pointer_edge(self):
        pass

    def make_config(self):
        layout = json.loads((ROOT / DEFAULT_LAYOUT).read_text())
        layout.update(touch_mode=self.mode, **self.options)
        if self.camera:
            for c in layout["orientations"]["landscape"]["layers"][0]["controls"]:
                if c["id"] == "mouse_secondary":
                    c["visible_when"] = "camera"
                if c["id"] == "mouse_primary":
                    c["visible_when"] = "gui"
        path = default_template_target(self.config_home)
        path.write_text(json.dumps(layout))
        self.cfg = path
        return path


def check(s, label, steps, expect, wait=0.16):
    mark = s.mark()
    s.send_touch(steps, extra_wait=wait)
    log = "\n".join(s.read_all_lines()[mark:])
    got = re.findall(r"BUTTON b=0x(11[01]) state=(down|up)", log)
    got = "".join(("L" if code == "110" else "R") if edge == "down" else
                  ("l" if code == "110" else "r") for code, edge in got)
    if got != expect:
        raise AssertionError(f"{label} expected {expect!r}, got {got!r}, events {log[-600:]}")
    print("PASS", label, flush=True)


def tap(x=.43, y=.36, ms=65):
    return [f"down 0 {x} {y}", f"nap {ms}", "up 0"]


def pad(enabled):
    s = OptionsSession("touchpad", {"touchpad": {"tap_to_click": enabled,
                         "double_tap_right_click": True, "double_tap_ms": 230}})
    try:
        check(s, "single tap", tap(), "Ll" if enabled else "", .34)
        check(s, "double tap", tap() + ["nap 65"] + tap(), "Rr" if enabled else "", .34)
        check(s, "two-finger tap", ["down 0 .43 .36", "down 1 .48 .37", "nap 60",
                                    "up 1", "up 0"], "Rr" if enabled else "", .34)
        mark = s.mark()
        check(s, "double tap and drag", tap() + ["nap 70", "down 0 .43 .36",
              "nap 45", "move 0 .47 .36", "nap 60", "move 0 .48 .38", "nap 40",
              "up 0"], "Ll" if enabled else "", .32)
        assert any(" MOTION " in line for line in s.read_all_lines()[mark:]), "motion lost"
        check(s, "explicit screen key", tap(.62, .075), "Ll")
    finally:
        s.cleanup()


def mappings(mode):
    opts = {"cursor_idle_hide_ms": 0, "touchscreen_hide_cursor": False,
            "gestures": {"enabled": True, "windows": [
                {"title": "hover_probe_x11",
                 "camera": {"tap": "right", "hold": "left", "hold_ms": 250},
                 "gui": {"tap": "left", "hold": "right", "hold_ms": 250}}]}}
    s = OptionsSession(mode, opts, camera=True)
    try:
        def wait_mode(name, mark):
            token = "PROBE_MODE mode=" + name
            lines = s.wait_until(lambda ls: any(token in l for l in ls[mark:]), timeout=6)
            assert any(token in l for l in lines[mark:]), token
            time.sleep(.24)
        wait_mode("camera", 0)
        mark = s.mark()
        check(s, "camera tap", tap(), "Rr")
        check(s, "camera hold down", ["down 0 .43 .36", "nap 310"], "L")
        check(s, "camera hold release", ["up 0"], "l")
        check(s, "camera SEC visible", tap(.71, .075), "Rr")
        check(s, "camera PRI hidden", tap(.62, .075), "Rr")
        wait_mode("gui", mark)
        time.sleep(.35)
        check(s, "GUI tap", tap(), "Ll")
        check(s, "GUI hold down", ["down 0 .43 .36", "nap 310"], "R")
        check(s, "GUI hold release", ["up 0"], "r")
        check(s, "GUI PRI visible", tap(.62, .075), "Ll")
        check(s, "GUI SEC hidden", tap(.71, .075), "Ll")
        check(s, "swipe cancels hold", ["down 0 .43 .36", "nap 45", "move 0 .50 .36",
                                       "nap 350", "up 0"], "")
    finally:
        s.cleanup()


def focus_and_cursor():
    opts = {"cursor_idle_hide_ms": 0, "touchscreen_hide_cursor": False,
            "gestures": {"enabled": True, "windows": [
                {"app_id": "HoverProbeX11",
                 "gui": {"tap": "right", "hold": "left", "hold_ms": 500}}]}}
    s = OptionsSession("touchscreen", opts)
    other = None
    try:
        check(s, "app_id mapping", tap(), "Rr")
        cursor(s, True)
        time.sleep(3.25)
        cursor(s, True)
        # Change focus between down and the long press deadline.
        mark = s.mark()
        s.send_touch(["down 0 .41 .34"], extra_wait=.06)
        path = s.dir / "other.log"
        with path.open("w") as log:
            other = subprocess.Popen([str(ROOT / "hover_probe"), "--motion"],
                                     env=s.base_env(), stdout=log, stderr=log)
        for _ in range(60):
            if "active toplevel: hover_probe [touch2key-hover-probe]" in s.outer_log.read_text():
                break
            time.sleep(.025)
        else:
            raise AssertionError("Wayland window did not receive focus")
        s.send_touch(["nap 560", "up 0"])
        assert "BUTTON b=" not in "".join(s.read_all_lines()[mark:]) + path.read_text()
        print("PASS pending hold cancelled on focus change")
        s.send_touch(tap(.46, .37))
        buttons = re.findall(r"BUTTON b=0x(11[01]) state=(down|up)", path.read_text())
        assert buttons == [("110", "down"), ("110", "up")], buttons
        print("PASS other window keeps normal tap")
        other.terminate()
        other.wait(timeout=3)
        other = None
        time.sleep(.35)
        check(s, "mapping restored after refocus", tap(.45, .38), "Rr")
        check(s, "hold before switching windows", ["down 0 .42 .36", "nap 600"], "L")
        with path.open("w") as log:
            other = subprocess.Popen([str(ROOT / "hover_probe"), "--motion"],
                                     env=s.base_env(), stdout=log, stderr=log)
        time.sleep(.45)
        s.send_touch(["up 0"])
        events = s.outer_log.read_text().split("vpointer button code=0x110 down")[-1]
        assert "vpointer button code=0x110 up" in events
        assert "state=down" not in path.read_text()
        print("PASS held button released on focus change")
    finally:
        if other:
            other.terminate()
            other.wait(timeout=3)
        s.cleanup()


def cursor(s, visible):
    x, y = s.current_pointer()
    cmd = ["grim", "-s", "1", "-g", f"{int(x)-6},{int(y)-6} 55x55", "-t", "ppm"]
    # A software cursor can also appear in a subsequent plain screencopy.
    # The flat probe paints this whole area RGB(24,160,120).
    frame = subprocess.check_output(cmd + ["-c", "-"], env=s.base_env(), timeout=4)
    rgb = frame.split(b"\n", 3)[-1]
    assert len(rgb) == 55 * 55 * 3
    delta = sum(rgb[i:i + 3] != bytes((24, 160, 120)) for i in range(0, len(rgb), 3))
    assert (delta > 20) == visible, f"cursor visibility expected {visible}, pixels {delta}"
    print("PASS cursor visible" if visible else "PASS cursor hidden", delta)


def idle():
    s = OptionsSession("touchscreen", {"cursor_idle_hide_ms": 650,
                       "touchscreen_hide_cursor": False, "gestures": {"enabled": True}})
    try:
        check(s, "normal tap without mapping", tap(), "Ll", .06)
        cursor(s, True)
        time.sleep(.9)
        cursor(s, False)
        check(s, "touch wakes idle pointer", tap(.38, .46), "Ll", .06)
        cursor(s, True)
    finally:
        s.cleanup()


if __name__ == "__main__":
    cases = {"focus": focus_and_cursor, "idle": idle, "double": lambda: pad(True), "disabled": lambda: pad(False),
             "pad": lambda: mappings("touchpad"), "direct": lambda: mappings("touchscreen")}
    for name in sys.argv[1:] or cases:
        print("Testing", name, flush=True)
        cases[name]()
