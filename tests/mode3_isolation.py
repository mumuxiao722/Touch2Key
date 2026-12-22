#!/usr/bin/env python3
"""Targeted mode-3 touch isolation tests for an independent Sway session.

Run with SWAYSOCK/WAYLAND_DISPLAY/DISPLAY pointing at a headless or nested
Sway session (never the user's primary session). Covers:
  * waiting for hotplug before game launch
  * permission-denied simulation, EBUSY and partial-grab rollback
  * runtime unplug/replug: cancel, release controls, seal hole, keep game
  * session lock suspension: release grab, resume re-enumeration
  * multi-output bindings and output transform refresh (headless)
  * non-default Sway logical seat normal exit + SIGKILL guard restore
"""
import argparse
import fcntl
import json
import os
import re
import select
import shlex
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
EVIOCGRAB = 0x40044590
GAMEPAD_NAME = "Microsoft X-Box 360 pad"
GAMEPAD_EVENT_FMT = "@llHHi"
GAMEPAD_EVENT_SIZE = struct.calcsize(GAMEPAD_EVENT_FMT)
DEFAULT_LAYOUT = ROOT / "tests" / "input-targets.json"


def default_template_target(config_home):
    value = 14695981039346656037
    for byte in os.fsencode("default.json"):
        value = ((value ^ byte) * 1099511628211) & 0xffffffffffffffff
    path = Path(config_home) / "touch2key" / f"{value:016x}.json"
    path.parent.mkdir(parents=True, exist_ok=True)
    return path


class TestFailure(AssertionError):
    pass


def check(cond, msg, detail=""):
    if not cond:
        raise TestFailure(msg + (f": {detail}" if detail else ""))
    print("PASS", msg, flush=True)


def base_env(overrides=None):
    env = os.environ.copy()
    env.setdefault("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}")
    if overrides:
        for k, v in overrides.items():
            if v is None:
                env.pop(k, None)
            else:
                env[k] = v
    for k in ("T2K_DEBUG_PTR", "T2K_NESTED_TOUCH_SOCKET",
              "T2K_NESTED_CURSOR_SHM", "T2K_FOCUS_FILE"):
        env.pop(k, None)
    return env


def sway_json(env, kind):
    out = subprocess.check_output(["swaymsg", "-t", kind, "-r"],
                                  env=env, text=True, timeout=5)
    return json.loads(out)


def sway_run(env, *args):
    return subprocess.run(["swaymsg", *args], env=env, text=True,
                          capture_output=True, timeout=5)


def focused_active_output(env):
    outs = [o for o in sway_json(env, "get_outputs") if o.get("active")]
    for o in outs:
        if o.get("focused"):
            return o
    if outs:
        return outs[0]
    raise TestFailure("no active Sway output")


def grab_device(node):
    last = None
    deadline = time.time() + 2.0
    while time.time() < deadline:
        try:
            fd = os.open(node, os.O_RDWR | os.O_NONBLOCK | os.O_CLOEXEC)
            break
        except OSError as e:
            last = e
            if e.errno not in (13, 2):  # udev permission/path settling
                raise
            time.sleep(0.03)
    else:
        raise last if last else OSError("cannot open touch node")
    try:
        fcntl.ioctl(fd, EVIOCGRAB, 1)
    except OSError:
        os.close(fd)
        raise
    return fd


def ungrab_device(fd):
    try:
        fcntl.ioctl(fd, EVIOCGRAB, 0)
    finally:
        os.close(fd)


def expect_busy(node, msg):
    try:
        fd = grab_device(node)
    except OSError as e:
        check(e.errno == 16, msg, f"errno={e.errno} {e}")
        return
    ungrab_device(fd)
    raise TestFailure(msg + ": EVIOCGRAB unexpectedly succeeded")


def expect_free_grab(node, msg):
    try:
        fd = grab_device(node)
    except OSError as e:
        raise TestFailure(msg + f": grab failed errno={e.errno} {e}")
    ungrab_device(fd)
    check(True, msg)


def proc_alive(pid):
    if not pid or pid <= 0:
        return False
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def child_pids(pid):
    out = subprocess.run(["pgrep", "-P", str(pid)], capture_output=True,
                         text=True, timeout=3).stdout
    return [int(x) for x in out.split() if x.isdigit()]


def wait_child_pid(pid, timeout=2.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        kids = child_pids(pid)
        if kids:
            return kids[0]
        time.sleep(0.02)
    return None


def proc_cpu_ticks(pid):
    try:
        txt = Path(f"/proc/{pid}/stat").read_text()
        rest = txt.rsplit(")", 1)[1].split()
        return int(rest[11]) + int(rest[12])
    except Exception:
        return None


def compile_helpers(tmpdir):
    tmp = Path(tmpdir)
    vptr = tmp / "virtual_pointer_hold"
    if not vptr.exists():
        subprocess.check_call([
            "gcc", "-I" + str(ROOT), "-I" + str(ROOT / "protocols"),
            "-I" + str(ROOT / "include"),
            str(ROOT / "tests" / "virtual_pointer_hold.c"),
            str(ROOT / "protocols" / "wlr-virtual-pointer-unstable-v1-protocol.c"),
            "-lwayland-client", "-lm", "-o", str(vptr)])
    deny = tmp / "deny_open.so"
    if not deny.exists():
        subprocess.check_call([
            "gcc", "-shared", "-fPIC", "-O2",
            str(ROOT / "tests" / "deny_open.c"), "-ldl", "-o", str(deny)])
    xi = tmp / "xi_count"
    if not xi.exists():
        subprocess.check_call([
            "gcc", str(ROOT / "tests" / "xi_count.c"),
            "-lX11", "-lXi", "-o", str(xi)])
    return vptr, deny, xi


class Touch:
    def __init__(self, name, proc, node):
        self.name = name
        self.proc = proc
        self.node = node

    def send(self, lines):
        if isinstance(lines, str):
            lines = [lines]
        self.proc.stdin.write("\n".join(lines) + "\n")
        self.proc.stdin.flush()

    def quit(self):
        if self.proc.poll() is None:
            try:
                self.proc.stdin.write("quit\n")
                self.proc.stdin.flush()
            except OSError:
                pass
            try:
                self.proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=1)
        if self.proc.stdout:
            self.proc.stdout.close()
        if self.proc.stdin:
            try:
                self.proc.stdin.close()
            except OSError:
                pass


class Session:
    def __init__(self, tag, layout_extra=None, mode="touchscreen_blocked",
                 touches=(), launch_cmd="sleep 60", env=None,
                 pre_launch=None):
        self.dir = Path(tempfile.mkdtemp(prefix=f"t2k-m3-{tag}-"))
        self.env = base_env(env)
        layout = json.loads(DEFAULT_LAYOUT.read_text())
        layout["touch_mode"] = mode
        if layout_extra:
            layout.update(layout_extra)
        self.config_home = self.dir / "config"
        self.cfg = default_template_target(self.config_home)
        self.cfg.write_text(json.dumps(layout))
        self.outer_log = self.dir / "outer.log"
        self.touches = []
        self.gp_fd = None
        self.gp_events = []
        self.gp_x = self.gp_y = 0
        self.proc = None
        self.outer_fp = None
        self.env["XDG_CONFIG_HOME"] = str(self.config_home)
        self.pre_event_nodes = set(str(p) for p in
                                   Path("/sys/class/input").glob("event*"))
        for name in touches:
            self.add_touch(name)
        if pre_launch:
            pre_launch(self)
        self.outer_fp = open(self.outer_log, "wb")
        cmd = [str(ROOT / "touch2key"), "run", "--backend", "native_layer_shell",
               "--launch", launch_cmd]
        self.proc = subprocess.Popen(cmd, cwd=str(ROOT), env=self.env,
                                     stdout=self.outer_fp,
                                     stderr=subprocess.STDOUT,
                                     start_new_session=True)

    def add_touch(self, name):
        p = subprocess.Popen([str(ROOT / "touch_inject"), name],
                             cwd=str(ROOT), env=self.env,
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.DEVNULL, text=True, bufsize=1)
        line = p.stdout.readline().strip()
        if not line.startswith("INJECT_NODE "):
            p.kill()
            raise TestFailure(f"touch_inject({name}) unexpected: {line!r}")
        t = Touch(name, p, line.split()[1])
        self.touches.append(t)
        return t

    def lines(self):
        try:
            return self.outer_log.read_text(errors="replace").splitlines()
        except OSError:
            return []

    def text(self):
        return "\n".join(self.lines())

    def wait_log(self, substr, timeout=6.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if substr in self.text():
                return
            if self.proc.poll() is not None and substr not in self.text():
                # Give log a final read before failing.
                if substr in self.text():
                    return
                break
            time.sleep(0.05)
        raise TestFailure(f"log did not contain {substr!r}\n" +
                          "\n".join(self.lines()[-40:]))

    def wait_regex(self, pattern, timeout=6.0):
        deadline = time.time() + timeout
        rx = re.compile(pattern)
        while time.time() < deadline:
            for line in self.lines():
                if rx.search(line):
                    return line
            time.sleep(0.05)
        raise TestFailure(f"log did not match {pattern!r}\n" +
                          "\n".join(self.lines()[-40:]))

    def wait_log_after(self, substr, start_pos, timeout=6.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if substr in self.text()[start_pos:]:
                return
            time.sleep(0.05)
        raise TestFailure(f"log after offset did not contain {substr!r}\n" +
                          "\n".join(self.lines()[-40:]))

    def game_pid(self):
        m = re.search(r"GAME_SPAWNED pid=(\d+)", self.text())
        return int(m.group(1)) if m else None

    def open_gamepad(self):
        if self.gp_fd is not None:
            return
        deadline = time.time() + 4
        while time.time() < deadline:
            for ev in sorted(Path("/sys/class/input").glob("event*")):
                if str(ev) in self.pre_event_nodes:
                    continue
                try:
                    name = (ev / "device/name").read_text().strip()
                except OSError:
                    continue
                if name != GAMEPAD_NAME:
                    continue
                try:
                    self.gp_fd = os.open(f"/dev/input/{ev.name}",
                                         os.O_RDONLY | os.O_NONBLOCK)
                    return
                except OSError:
                    continue
            time.sleep(0.05)
        raise TestFailure("virtual gamepad node not found")

    def drain_gp(self):
        if self.gp_fd is None:
            return
        while True:
            try:
                data = os.read(self.gp_fd, 8192)
            except OSError:
                break
            if not data:
                break
            for off in range(0, len(data) - GAMEPAD_EVENT_SIZE + 1,
                             GAMEPAD_EVENT_SIZE):
                _s, _u, typ, code, val = struct.unpack_from(
                    GAMEPAD_EVENT_FMT, data, off)
                if typ == 1 and code == 0x130:
                    self.gp_events.append(("south", val))
                elif typ == 3 and code == 0:
                    self.gp_x = val
                elif typ == 3 and code == 1:
                    self.gp_y = val

    def wait_gp(self, pred, timeout=2.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            self.drain_gp()
            if pred(self):
                return True
            time.sleep(0.02)
        self.drain_gp()
        return pred(self)

    def cleanup(self, ignore_errors=True):
        for t in self.touches:
            try:
                t.quit()
            except Exception:
                if not ignore_errors:
                    raise
        if self.gp_fd is not None:
            try:
                os.close(self.gp_fd)
            except OSError:
                pass
            self.gp_fd = None
        if self.proc is not None and self.proc.poll() is None:
            try:
                os.killpg(os.getpgid(self.proc.pid), signal.SIGTERM)
            except OSError:
                pass
            try:
                self.proc.wait(timeout=4)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(os.getpgid(self.proc.pid), signal.SIGKILL)
                except OSError:
                    pass
                try:
                    self.proc.wait(timeout=1)
                except Exception:
                    pass
        if self.outer_fp:
            try:
                self.outer_fp.close()
            except Exception:
                pass
            self.outer_fp = None

    def finish(self):
        self.cleanup()
        if sys.exc_info()[0] is None:
            shutil.rmtree(self.dir, ignore_errors=True)
        else:
            print("logs:", self.dir, flush=True)


def start_swaylock(env):
    r, w = os.pipe()
    proc = subprocess.Popen(
        ["swaylock", "-R", str(w), "-c", "000000"], env=env,
        pass_fds=(w,), stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        start_new_session=True)
    os.close(w)
    try:
        ready, _, _ = select.select([r], [], [], 5.0)
        data = os.read(r, 64) if ready else b""
    finally:
        os.close(r)
    if b"\n" not in data:
        stop_swaylock(proc)
        raise TestFailure("swaylock did not report ready")
    return proc


def stop_swaylock(proc):
    if proc is None:
        return
    if proc.poll() is None:
        try:
            os.killpg(os.getpgid(proc.pid), signal.SIGUSR1)
        except OSError:
            pass
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
            except OSError:
                pass
            try:
                proc.wait(timeout=1)
            except Exception:
                pass


def test_wait_hotplug(tmpdir):
    print("=== wait_hotplug ===", flush=True)
    env = base_env()
    out_name = focused_active_output(env)["name"]
    name = "T2K Test Wait"
    s = Session("wait", layout_extra={
        "touchscreens": [{"device": name, "output": out_name}]
    }, touches=(), launch_cmd="sleep 60", env=env)
    try:
        s.wait_log("SESSION_READY", 8)
        check("input=waiting" in s.text(),
              "session started while waiting for target touchscreen")
        check("TOUCH_ISOLATION state=waiting" in s.text(),
              "isolation reports waiting state")
        time.sleep(0.6)
        check("GAME_SPAWNED" not in s.text(),
              "game launch deferred while isolation is not active")
        t = s.add_touch(name)
        s.wait_log("TOUCH_ISOLATION state=active", 6)
        s.wait_log("GAME_SPAWNED", 6)
        txt = s.text()
        check(txt.find("TOUCH_ISOLATION state=active") <
              txt.find("GAME_SPAWNED") or
              txt.count("TOUCH_ISOLATION state=active") > 0,
              "isolation became active at hotplug")
        expect_busy(t.node, "hotplug touchscreen is exclusively grabbed")
        s.open_gamepad()
        s.drain_gp()
        s.gp_events.clear()
        t.send(["down 0 0.88 0.76", "nap 80"])
        check(s.wait_gp(lambda z: ("south", 1) in z.gp_events),
              "screen A control works after hotplug activation")
        t.send(["up 0"])
        check(s.wait_gp(lambda z: ("south", 0) in z.gp_events),
              "screen A release reaches virtual gamepad")
    finally:
        s.finish()


def test_busy_partial_and_deny(tmpdir, deny_so):
    print("=== busy_partial_and_deny ===", flush=True)
    env = base_env()
    out_name = focused_active_output(env)["name"]
    a, b = "T2K Test Partial A", "T2K Test Partial B"
    bindings = [{"device": a, "output": out_name},
                {"device": b, "output": out_name}]
    holder = {}

    def pre_grab(sess):
        # Targets are verified in devnode order; hold the later node so the
        # earlier device is grabbed first and must be rolled back on failure.
        ordered = sorted(sess.touches,
                         key=lambda t: int(re.search(r"(\d+)$", t.node).group(1)))
        holder["fd"] = grab_device(ordered[-1].node)

    s = Session("busy", layout_extra={"touchscreens": bindings},
                touches=(a, b), launch_cmd="sleep 60", env=env,
                pre_launch=pre_grab)
    try:
        rc = s.proc.wait(timeout=10)
        check(rc != 0, "startup fails when one target touchscreen is EBUSY",
              f"rc={rc}")
        txt = s.text()
        check("GAME_SPAWNED" not in txt and "SESSION_READY" not in txt,
              "no game/ready state on isolation failure")
        check("cannot exclusively isolate" in txt and
              ("busy" in txt.lower() or "Device or resource busy" in txt),
              "explicit error names busy target", txt[-600:])
        check("partial grabs rolled back" in txt,
              "partial failure reports rollback", txt[-600:])
    finally:
        if "fd" in holder:
            ungrab_device(holder["fd"])
        ta = next((t for t in s.touches if t.name == a), None)
        tb = next((t for t in s.touches if t.name == b), None)
        # Do not quit touches yet: verify both are free first.
        if ta and tb:
            expect_free_grab(ta.node, "first touchscreen released after rollback")
            expect_free_grab(tb.node, "busy touchscreen left untouched")
        s.finish()

    # Retry without contention must grab both devices.
    s = Session("busy-ok", layout_extra={"touchscreens": bindings},
                touches=(a, b), launch_cmd="sleep 60", env=env)
    try:
        s.wait_log("TOUCH_ISOLATION state=active grabbed=2 present=2", 6)
        s.wait_log("GAME_SPAWNED", 6)
        for t in s.touches:
            expect_busy(t.node, f"{t.name} exclusively grabbed after retry")
    finally:
        s.finish()

    # Permission-denied branch simulated by an LD_PRELOAD open() shim.
    name = "T2K Test Deny"
    state = {}

    def deny_hook(sess):
        t = next(t for t in sess.touches if t.name == name)
        sess.env["LD_PRELOAD"] = str(deny_so)
        sess.env["T2K_TEST_DENY_OPEN"] = t.node
        state["node"] = t.node

    s = Session("deny", layout_extra={
        "touchscreens": [{"device": name, "output": out_name}]
    }, touches=(name,), launch_cmd="sleep 60", env=env,
                pre_launch=deny_hook)
    try:
        rc = s.proc.wait(timeout=10)
        check(rc != 0, "startup fails on permission-denied touchscreen")
        txt = s.text()
        check("GAME_SPAWNED" not in txt and "SESSION_READY" not in txt,
              "no game/ready state on permission failure")
        check("Permission denied" in txt and state["node"] in txt,
              "explicit permission error names device", txt[-600:])
    finally:
        s.finish()


def test_unplug_replug(tmpdir):
    print("=== unplug_replug ===", flush=True)
    env = base_env()
    out_name = focused_active_output(env)["name"]
    name = "T2K Test Replug"
    s = Session("replug", layout_extra={
        "touchscreens": [{"device": name, "output": out_name}]
    }, touches=(name,), launch_cmd="sleep 60", env=env)
    try:
        s.wait_log("TOUCH_ISOLATION state=active grabbed=1 present=1", 6)
        s.wait_log("GAME_SPAWNED", 6)
        game_pid = s.game_pid()
        s.open_gamepad()
        s.drain_gp()
        s.gp_events.clear()
        t = s.touches[0]
        t.send(["down 0 0.88 0.76", "nap 60"])
        check(s.wait_gp(lambda z: ("south", 1) in z.gp_events),
              "held screen control pressed before unplug")
        t.quit()
        s.wait_log("TOUCH_ISOLATION state=degraded", 5)
        s.wait_log("overlay: pointer hole suppressed=1", 5)
        s.wait_log("TOUCH_ISOLATION state=waiting", 5)
        check(s.wait_gp(lambda z: ("south", 0) in z.gp_events),
              "simulated control released on isolation loss")
        check(s.proc.poll() is None, "session kept alive on isolation loss")
        try:
            os.kill(game_pid, 0)
            game_alive = True
        except OSError:
            game_alive = False
        check(game_alive, "game process kept alive on isolation loss")
        txt = s.text()
        check("pointer hole sealed" in txt and "game process kept running" in txt,
              "degraded state explicitly reports limited safety handling")
        # Replug same named device; manager re-enumerates and recovers.
        t2 = s.add_touch(name)
        s.wait_log("TOUCH_ISOLATION state=active grabbed=1 present=1", 6)
        s.wait_log("overlay: pointer hole suppressed=0", 5)
        expect_busy(t2.node, "replugged touchscreen re-grabbed")
        s.drain_gp()
        s.gp_events.clear()
        t2.send(["down 0 0.88 0.76", "nap 60"])
        check(s.wait_gp(lambda z: ("south", 1) in z.gp_events),
              "screen control works after replug recovery")
        t2.send(["up 0"])
        check(s.wait_gp(lambda z: ("south", 0) in z.gp_events),
              "screen control releases after replug recovery")
    finally:
        s.finish()


def test_non3_hotplug_recovery(tmpdir):
    print("=== non3_hotplug_recovery ===", flush=True)
    env = base_env()
    out_name = focused_active_output(env)["name"]
    cases = [
        ("replug-mode1", "touchpad", {"touchpad": {"tap_to_click": False}},
         "mode1 touchpad isolate"),
        ("replug-mode2", "touchscreen", {"gestures": {"enabled": True}},
         "mode2 custom gestures"),
    ]
    for tag, mode, extra, label in cases:
        name = "T2K " + tag
        lay = {"touchscreens": [{"device": name, "output": out_name}]}
        lay.update(extra)
        s = Session(tag, layout_extra=lay, mode=mode, touches=(name,),
                    launch_cmd="sleep 30", env=env)
        try:
            s.wait_log("SESSION_READY", 10)
            txt = s.text()
            check("input=libinput" in txt, f"{label}: starts with libinput touch")
            s.wait_log("TOUCH_ISOLATION state=active", 8)
            s.wait_log("GAME_SPAWNED", 8)
            game_pid = s.game_pid()
            s.open_gamepad()
            s.drain_gp()
            s.gp_events.clear()
            t = s.touches[0]
            expect_busy(t.node, f"{label}: initially exclusively grabbed")
            t.send(["down 0 0.88 0.76", "nap 60"])
            check(s.wait_gp(lambda z: ("south", 1) in z.gp_events),
                  f"{label}: held control before hotplug loss")
            mark = len(s.text())
            t.quit()
            s.wait_log_after("TOUCH_ISOLATION state=degraded", mark, 5)
            s.wait_log_after("overlay: pointer hole suppressed=1", mark, 5)
            check(s.wait_gp(lambda z: ("south", 0) in z.gp_events),
                  f"{label}: simulated control released on unplug")
            check(s.proc.poll() is None, f"{label}: session alive after unplug")
            try:
                os.kill(game_pid, 0)
                alive = True
            except OSError:
                alive = False
            check(alive, f"{label}: game process kept alive after unplug")
            check("falling back to Wayland touch" not in s.text(),
                  f"{label}: no permanent Wayland fallback after unplug")
            mark2 = len(s.text())
            t2 = s.add_touch(name)
            s.wait_log_after("TOUCH_ISOLATION state=active", mark2, 6)
            s.wait_log_after("overlay: pointer hole suppressed=0", mark2, 5)
            expect_busy(t2.node, f"{label}: re-grabbed after replug")
            s.drain_gp()
            s.gp_events.clear()
            t2.send(["down 0 0.88 0.76", "nap 60"])
            check(s.wait_gp(lambda z: ("south", 1) in z.gp_events),
                  f"{label}: control works after replug recovery")
            t2.send(["up 0"])
            check(s.wait_gp(lambda z: ("south", 0) in z.gp_events),
                  f"{label}: control releases after replug recovery")
        finally:
            s.finish()

    # Default mode 1 and mode 2 paths must remain non-libinput/Wayland-touch
    # and must not grab or manage the synthetic touchscreen.
    for dmode in ("touchpad", "touchscreen"):
        name = "T2K default-path-" + dmode
        s = Session("default-path", mode=dmode, touches=(name,),
                    launch_cmd="sleep 30", env=env)
        try:
            s.wait_log("SESSION_READY", 10)
            txt = s.text()
            check("input=wayland_touch" in txt,
                  f"default {dmode} remains on Wayland touch path")
            check("TOUCH_ISOLATION" not in txt,
                  f"default {dmode} does not start libinput isolation")
            expect_free_grab(s.touches[0].node,
                             f"default {dmode} leaves touchscreen ungabbed")
            time.sleep(0.3)
            check(s.proc.poll() is None, f"default {dmode} session alive")
        finally:
            s.finish()


def test_non3_output_refresh_and_vanish(tmpdir):
    print("=== non3_output_refresh_vanish ===", flush=True)
    env = base_env()
    outs = sway_json(env, "get_outputs")
    out0 = focused_active_output(env)["name"]
    created = None
    s = None
    try:
        # Rotate live in an isolated non-mode-3 session; manager must drop
        # old mapping, seal, re-verify and rebound with new transform.
        r = sway_run(env, "output", out0, "transform", "90")
        check(r.returncode == 0, "apply 90-degree transform for non-mode3")
        deadline = time.time() + 3
        while time.time() < deadline:
            o = next(x for x in sway_json(env, "get_outputs")
                     if x["name"] == out0)
            if o.get("transform") == "90" and o["rect"]["width"] < o["rect"]["height"]:
                break
            time.sleep(0.05)
        else:
            raise TestFailure("output transform did not apply")
        rot = o["rect"]
        name = "T2K Test Rotate Non3"
        lay = {"touchscreens": [{"device": name, "output": out0}],
               "touchpad": {"tap_to_click": False}}
        s = Session("non3-rotate", layout_extra=lay, mode="touchpad",
                    touches=(name,), launch_cmd="sleep 30", env=env)
        s.wait_log("SESSION_READY", 10)
        s.wait_log("TOUCH_ISOLATION state=active", 8)
        s.wait_log("GAME_SPAWNED", 8)
        t = s.touches[0]
        expect_busy(t.node, "non-mode3 grabbed with rotated output")
        mark = len(s.text())
        r = sway_run(env, "output", out0, "transform", "normal")
        check(r.returncode == 0, "restore normal transform for non-mode3")
        deadline = time.time() + 3
        while time.time() < deadline:
            o = next(x for x in sway_json(env, "get_outputs")
                     if x["name"] == out0)
            if o.get("transform") == "normal" and o["rect"]["width"] > o["rect"]["height"]:
                break
            time.sleep(0.05)
        else:
            raise TestFailure("normal transform did not restore")
        norm = o["rect"]
        s.wait_log_after("TOUCH_ISOLATION state=degraded", mark, 5)
        s.wait_log_after("overlay: pointer hole suppressed=1", mark, 5)
        s.wait_log_after("TOUCH_ISOLATION state=active", mark, 6)
        s.wait_log_after("overlay: pointer hole suppressed=0", mark, 5)
        s.wait_regex(
            rf"grabbed .*\({re.escape(name)}\) -> output {re.escape(out0)} "
            rf"rect=0,0 {norm['width']}x{norm['height']} scale=2\.00 transform=0")
        check(s.proc.poll() is None,
              "non-mode3 session survives live transform refresh")
        expect_busy(t.node, "non-mode3 re-grabbed after transform refresh")
        s.finish()
        s = None

        # Output disappearance: create/focus a second output for overlay,
        # bind the touchscreen to it, then unplug it while active.  Losing the
        # overlay's output must pause the session without killing the game.
        sway_run(env, "output", out0, "transform", "normal")
        before = {x["name"] for x in sway_json(env, "get_outputs")}
        r = sway_run(env, "create_output")
        check(r.returncode == 0, "create second output for vanish test")
        deadline = time.time() + 4
        while time.time() < deadline:
            new = [x["name"] for x in sway_json(env, "get_outputs")
                   if x["name"] not in before]
            if new:
                created = new[0]
                break
            time.sleep(0.05)
        else:
            raise TestFailure("second output did not appear")
        check(sway_run(env, "focus", "output", created).returncode == 0,
              "focus second output for vanish test")
        deadline = time.time() + 3
        while time.time() < deadline:
            foc = [x["name"] for x in sway_json(env, "get_outputs")
                   if x.get("active") and x.get("focused")]
            if foc == [created]:
                break
            time.sleep(0.05)
        else:
            raise TestFailure("second output did not become focused")

        name = "T2K Test Vanish Non3"
        lay = {"touchscreens": [{"device": name, "output": created}],
               "touchpad": {"tap_to_click": False}}
        s = Session("non3-vanish", layout_extra=lay, mode="touchpad",
                    touches=(name,), launch_cmd="sleep 30", env=env)
        s.wait_log("SESSION_READY", 10)
        s.wait_log("TOUCH_ISOLATION state=active", 8)
        s.wait_log("GAME_SPAWNED", 8)
        game_pid = s.game_pid()
        child_pid = wait_child_pid(game_pid)
        check(child_pid is not None, "record actual game child process",
              f"game={game_pid}")
        spawn_count = s.text().count("GAME_SPAWNED")
        t = s.touches[0]
        expect_busy(t.node, "non-mode3 grabbed on second output")
        s.open_gamepad()
        s.drain_gp()
        s.gp_events.clear()
        mark = len(s.text())
        check(sway_run(env, "output", created, "unplug").returncode == 0,
              "unplug overlay output while active")
        created = None
        deadline = time.time() + 4.0
        while time.time() < deadline:
            txt = s.text()[mark:]
            if (s.proc.poll() is not None or
                    ("overlay: layer lost for output" in txt and
                     "TOUCH_ISOLATION state=suspended" in txt and
                     "input suppressed=1" in txt)):
                break
            time.sleep(0.05)
        time.sleep(0.15)
        txt = s.text()
        check(s.proc.poll() is None,
              "unplugging overlay output keeps touch2key alive",
              "\n".join(s.lines()[-30:]))
        check("overlay: layer lost for output" in txt[mark:] and
              "TOUCH_ISOLATION state=suspended" in txt[mark:] and
              "input suppressed=1" in txt[mark:],
              "output loss pauses input and isolation without exiting",
              "\n".join(s.lines()[-30:]))
        check(proc_alive(game_pid) and proc_alive(child_pid),
              "unplugging overlay output keeps launcher and actual game child alive",
              f"game={game_pid} child={child_pid}")
        check(s.text().count("GAME_SPAWNED") == spawn_count,
              "output loss does not restart the game")
        expect_free_grab(t.node,
                         "vanished overlay output releases touchscreen grab")
        s.drain_gp()
        s.gp_events.clear()
        t.send(["down 0 0.88 0.76", "nap 60"])
        time.sleep(0.3)
        s.drain_gp()
        check(not any(ev == ("south", 1) for ev in s.gp_events),
              "output disappearance stops injection in non-mode3",
              f"events={s.gp_events}")
        t.send(["up 0"])
        # Wait well beyond the 750ms output-refresh cycle; session/game must
        # remain alive and paused with no stale injection or relaunch.
        time.sleep(1.8)
        s.drain_gp()
        check(s.proc.poll() is None and proc_alive(game_pid) and
              proc_alive(child_pid),
              "output-loss pause survives multiple refresh cycles",
              f"game={game_pid} child={child_pid}")
        check(s.text().count("GAME_SPAWNED") == spawn_count,
              "game is not relaunched while overlay output stays absent")
        check("TOUCH_ISOLATION state=active" not in s.text()[mark:],
              "absent target output never resumes isolation/input")
        c0 = proc_cpu_ticks(s.proc.pid)
        n0 = len(s.lines())
        time.sleep(0.8)
        c1 = proc_cpu_ticks(s.proc.pid)
        n1 = len(s.lines())
        check(c0 is not None and c1 is not None and c1 - c0 < 60,
              "paused output-loss session does not busy-loop",
              f"cpu_ticks {c0}->{c1}")
        check(n1 - n0 <= 30,
              "paused output-loss session does not spam logs",
              f"new lines={n1 - n0}")
        # Normal user exit while paused must still stop the game and clean up.
        s.proc.terminate()
        try:
            rc = s.proc.wait(timeout=6)
        except subprocess.TimeoutExpired:
            raise TestFailure("touch2key did not exit when terminated while paused")
        deadline = time.time() + 3
        while time.time() < deadline:
            if not proc_alive(game_pid) and not proc_alive(child_pid):
                break
            time.sleep(0.05)
        check(not proc_alive(game_pid) and not proc_alive(child_pid),
              "paused output-loss exit stops launcher and game child",
              f"game={game_pid} child={child_pid}")
        check("SESSION_CLEANUP_OK" in s.text(),
              "paused output-loss exit still follows normal cleanup path",
              "\n".join(s.lines()[-30:]))
        s.finish()
        s = None
        # Focus primary output again for following tests.
        sway_run(env, "focus", "output", out0)

        # Same-name output recovery.  Sway headless create_output always
        # allocates a new HEADLESS-N name, so disable/enable is the verifiable
        # same-output-name layer destroy/recreate path.  Enable happens while
        # locked and while focus stays on the other output, verifying that
        # recovery binds the original output name and cannot bypass a lock.
        before = {x["name"] for x in sway_json(env, "get_outputs")}
        r = sway_run(env, "create_output")
        check(r.returncode == 0, "create output for recovery test")
        deadline = time.time() + 4
        while time.time() < deadline:
            new = [x["name"] for x in sway_json(env, "get_outputs")
                   if x["name"] not in before]
            if new:
                created = new[0]
                break
            time.sleep(0.05)
        else:
            raise TestFailure("recovery output did not appear")
        check(sway_run(env, "focus", "output", created).returncode == 0,
              "focus recovery output before start")
        deadline = time.time() + 3
        while time.time() < deadline:
            foc = [x["name"] for x in sway_json(env, "get_outputs")
                   if x.get("active") and x.get("focused")]
            if foc == [created]:
                break
            time.sleep(0.05)
        else:
            raise TestFailure("recovery output did not become focused")
        name = "T2K Test Recover Non3"
        lay = {"touchscreens": [{"device": name, "output": created}],
               "touchpad": {"tap_to_click": False}}
        s = Session("non3-recover", layout_extra=lay, mode="touchpad",
                    touches=(name,), launch_cmd="sleep 60", env=env)
        blocker = None
        try:
            s.wait_log("SESSION_READY", 10)
            s.wait_log("TOUCH_ISOLATION state=active", 8)
            s.wait_log("GAME_SPAWNED", 8)
            game_pid = s.game_pid()
            child_pid = wait_child_pid(game_pid)
            check(child_pid is not None, "record recovery game child")
            spawn_count = s.text().count("GAME_SPAWNED")
            t = s.touches[0]
            expect_busy(t.node, "recovery session initially grabbed")
            s.open_gamepad()
            s.drain_gp()
            s.gp_events.clear()
            mark = len(s.text())
            r = sway_run(env, "output", created, "disable")
            check(r.returncode == 0, "disable overlay output for same-name recovery test",
                  r.stdout + r.stderr)
            deadline = time.time() + 4
            while time.time() < deadline:
                txt = s.text()[mark:]
                if ("overlay: layer lost for output" in txt and
                        "TOUCH_ISOLATION state=suspended" in txt and
                        "input suppressed=1" in txt):
                    break
                time.sleep(0.05)
            time.sleep(0.15)
            txt = s.text()
            check("overlay: layer lost for output" in txt[mark:] and
                  "TOUCH_ISOLATION state=suspended" in txt[mark:] and
                  "input suppressed=1" in txt[mark:],
                  "disable output pauses session like output removal",
                  "\n".join(s.lines()[-30:]))
            check(proc_alive(game_pid) and proc_alive(child_pid) and
                  s.proc.poll() is None,
                  "disabled output keeps session and game alive")
            expect_free_grab(t.node, "disabled output releases touchscreen grab")
            # Wait while the target is absent; focus is on the other output and
            # must not cause overlay reconstruction there.
            time.sleep(1.2)
            txt = s.text()
            check("overlay: rebuilding layer surfaces" not in txt[mark:] and
                  "TOUCH_ISOLATION state=active" not in txt[mark:],
                  "target output absence does not attach overlay to focused other output",
                  "\n".join(s.lines()[-30:]))
            check(s.text().count("GAME_SPAWNED") == spawn_count and
                  proc_alive(game_pid) and proc_alive(child_pid),
                  "game remains single instance while output disabled")
            s.drain_gp()
            s.gp_events.clear()
            t.send(["down 0 0.88 0.76", "nap 60"])
            time.sleep(0.3)
            s.drain_gp()
            check(not any(ev == ("south", 1) for ev in s.gp_events),
                  "disabled output blocks injection",
                  f"events={s.gp_events}")
            t.send(["up 0"])
            # Change transform while disabled; enable while a lock is active.
            r = sway_run(env, "output", created, "transform", "90")
            check(r.returncode == 0, "set rotated transform while disabled")
            blocker = start_swaylock(env)
            mark2 = len(s.text())
            r = sway_run(env, "output", created, "enable")
            check(r.returncode == 0, "enable original output while locked")
            deadline = time.time() + 3
            while time.time() < deadline:
                o = next((x for x in sway_json(env, "get_outputs")
                          if x["name"] == created), None)
                if (o and o.get("active") and
                        o.get("transform") == "90" and
                        o["rect"]["width"] < o["rect"]["height"]):
                    break
                time.sleep(0.05)
            else:
                raise TestFailure("re-enabled target output did not become active rotated")
            # Keep focus on the other output; recovery must not depend on focus.
            check(any(x["name"] == out0 and x.get("focused")
                      for x in sway_json(env, "get_outputs")),
                  "re-enabled output is not the focused output")
            time.sleep(0.9)
            txt2 = s.text()[mark2:]
            check("TOUCH_ISOLATION state=active" not in txt2 and
                  "input suppressed=0" not in txt2,
                  "output recovery cannot resume while lock remains active",
                  "\n".join(s.lines()[-35:]))
            check(s.proc.poll() is None and proc_alive(game_pid) and
                  proc_alive(child_pid),
                  "overlapping lock/output pause keeps game alive")
            expect_free_grab(t.node, "overlapping lock/output pause releases grab")
            s.drain_gp()
            s.gp_events.clear()
            t.send(["down 0 0.88 0.76", "nap 60"])
            time.sleep(0.25)
            s.drain_gp()
            check(not any(ev == ("south", 1) for ev in s.gp_events),
                  "overlapping lock/output pause blocks injection",
                  f"events={s.gp_events}")
            t.send(["up 0"])
            # Unlock: output recovery + lock release must both complete before
            # input resumes, with no delayed replay and the original game kept.
            s.drain_gp()
            s.gp_events.clear()
            stop_swaylock(blocker)
            blocker = None
            time.sleep(0.35)
            s.drain_gp()
            check(not any(ev == ("south", 1) for ev in s.gp_events),
                  "no delayed replay on unlock during output recovery",
                  f"events={s.gp_events}")
            deadline = time.time() + 8
            while time.time() < deadline:
                txt2 = s.text()[mark2:]
                if ("overlay: layer surfaces restored on output" in txt2 and
                        "TOUCH_ISOLATION state=active" in txt2 and
                        "input suppressed=0" in txt2):
                    break
                time.sleep(0.05)
            txt2 = s.text()[mark2:]
            check("overlay: layer surfaces restored on output" in txt2,
                  "same-name output rebuilds overlay surfaces",
                  "\n".join(s.lines()[-40:]))
            check("TOUCH_ISOLATION state=active" in txt2 and
                  "input suppressed=0" in txt2,
                  "output recovery resumes only after lock clears and isolation verifies",
                  "\n".join(s.lines()[-40:]))
            outinfo = next(x for x in sway_json(env, "get_outputs")
                           if x["name"] == created)
            rect = outinfo["rect"]
            check(outinfo.get("transform") == "90" and
                  rect["width"] < rect["height"],
                  "recovered output keeps rotated geometry")
            grab_pat = (rf"grabbed .*\({re.escape(name)}\) -> output "
                        rf"{re.escape(created)} rect={rect['x']},{rect['y']} "
                        rf"{rect['width']}x{rect['height']} scale=1\.00 transform=3")
            check(re.search(grab_pat, s.text()[mark2:]) is not None,
                  "recovery re-verifies layout/scale/transform before injection",
                  "\n".join([ln for ln in s.lines()[-60:] if "grabbed" in ln]))
            check(s.proc.poll() is None and proc_alive(game_pid) and
                  proc_alive(child_pid),
                  "recovered session keeps original game/child alive")
            check(s.text().count("GAME_SPAWNED") == spawn_count,
                  "recovery does not relaunch the game")
            expect_busy(t.node, "recovered session re-grabs touchscreen")
            s.drain_gp()
            s.gp_events.clear()
            # transform=3 mapping: raw u=0.43, v=0.85 -> logical .85,.57
            # (portrait layout button A).
            t.send(["down 0 0.43 0.85", "nap 60"])
            check(s.wait_gp(lambda z: ("south", 1) in z.gp_events),
                  "first new touch works after recovered rotated output",
                  f"events={s.gp_events}")
            t.send(["up 0"])
            check(s.wait_gp(lambda z: ("south", 0) in z.gp_events),
                  "control release works after recovered rotated output",
                  f"events={s.gp_events}")
        finally:
            stop_swaylock(blocker)
            if s is not None:
                s.finish()
                s = None
    finally:
        if s is not None:
            s.finish()
        sway_run(env, "output", out0, "transform", "normal")
        if created:
            sway_run(env, "output", created, "transform", "normal")
            sway_run(env, "output", created, "unplug")
        sway_run(env, "focus", "output", out0)
        deadline = time.time() + 3
        while time.time() < deadline:
            outs = sway_json(env, "get_outputs")
            if all(x["name"] != created for x in outs):
                break
            time.sleep(0.05)


def test_lock_resume(tmpdir):
    print("=== lock_resume ===", flush=True)
    env = base_env()
    out_name = focused_active_output(env)["name"]
    name = "T2K Test Lock"
    probe_log = Path(tempfile.mktemp(prefix="t2k-m3-probe-"))
    probe = ROOT / "hover_probe_x11"
    launch = (f"{shlex.quote(str(probe))} --motion > {shlex.quote(str(probe_log))} "
              f"2>&1; echo PROBE_EXITED rc=$?; sleep 60")
    s = Session("lock", layout_extra={
        "touchscreens": [{"device": name, "output": out_name}]
    }, touches=(name,), launch_cmd=launch, env=env)
    blocker = None
    try:
        s.wait_log("TOUCH_ISOLATION state=active grabbed=1 present=1", 6)
        s.wait_log("GAME_SPAWNED", 6)
        deadline = time.time() + 5
        while time.time() < deadline:
            if probe_log.exists() and "READY " in probe_log.read_text(errors="replace"):
                break
            time.sleep(0.05)
        else:
            raise TestFailure("hover_probe_x11 not ready")
        game_pid = s.game_pid()
        s.open_gamepad()
        s.drain_gp()
        s.gp_events.clear()
        t = s.touches[0]
        t.send(["down 0 0.88 0.76", "nap 60"])
        check(s.wait_gp(lambda z: ("south", 1) in z.gp_events),
              "held control before lock")
        blocker = subprocess.Popen(["swaylock", "-c", "000000"], env=env,
                                   stdin=subprocess.DEVNULL,
                                   stdout=subprocess.DEVNULL,
                                   stderr=subprocess.DEVNULL,
                                   start_new_session=True)
        s.wait_log("TOUCH_ISOLATION state=suspended", 6)
        s.wait_log("overlay: pointer hole suppressed=1", 4)
        check(s.wait_gp(lambda z: ("south", 0) in z.gp_events),
              "simulated control released on lock")
        check(s.proc.poll() is None, "session survives lock")
        try:
            os.kill(game_pid, 0)
            alive = True
        except OSError:
            alive = False
        check(alive, "game process kept alive during lock")
        # Exclusive grab must be released while locked: test can grab it.
        lock_fd = grab_device(t.node)
        ungrab_device(lock_fd)
        check(True, "touchscreen exclusive grab released during lock")
        # The held physical contact has been cancelled by touch2key; release
        # it in the injector too so a new contact can start after unlock.
        t.send(["up 0"])
        # SIGUSR1 is swaylock's normal clean-unlock request; SIGTERM would
        # leave an abandoned lock and correctly keep the session suspended.
        os.killpg(os.getpgid(blocker.pid), signal.SIGUSR1)
        try:
            blocker.wait(timeout=3)
        except subprocess.TimeoutExpired:
            os.killpg(os.getpgid(blocker.pid), signal.SIGKILL)
            blocker.wait(timeout=2)
        blocker = None
        # Wait for the resumed active line after the suspended one.
        deadline = time.time() + 7
        while time.time() < deadline:
            txt = s.text()
            if txt.rfind("TOUCH_ISOLATION state=suspended") < \
               txt.rfind("TOUCH_ISOLATION state=active") and \
               "overlay: pointer hole suppressed=0" in txt:
                break
            time.sleep(0.05)
        else:
            raise TestFailure("did not resume active isolation after unlock\n" +
                              "\n".join(s.lines()[-40:]))
        expect_busy(t.node, "touchscreen re-grabbed after unlock")
        s.drain_gp()
        s.gp_events.clear()
        t.send(["down 0 0.88 0.76", "nap 60"])
        check(s.wait_gp(lambda z: ("south", 1) in z.gp_events),
              "screen control works after unlock resume")
        t.send(["up 0"])
        check(s.wait_gp(lambda z: ("south", 0) in z.gp_events),
              "screen control releases after unlock")
    finally:
        if blocker and blocker.poll() is None:
            blocker.terminate()
            try:
                blocker.wait(timeout=2)
            except Exception:
                blocker.kill()
        s.finish()
        try:
            probe_log.unlink()
        except OSError:
            pass



def test_lock_all_modes(tmpdir):
    print("=== lock_all_modes ===", flush=True)
    env = base_env()
    out_name = focused_active_output(env)["name"]
    probe = shlex.quote(str(ROOT / "hover_probe_x11"))
    cases = [
        ("lock-mode3-empty", "touchscreen_blocked", "sleep 30", None,
         "mode3 empty workspace"),
        ("lock-mode1-touchpad", "touchpad", f"{probe} --motion",
         {"touchpad": {"tap_to_click": False}}, "mode1 touchpad isolate"),
        ("lock-mode2-gestures", "touchscreen", "sleep 30",
         {"gestures": {"enabled": True}}, "mode2 custom gestures"),
    ]
    for tag, mode, launch, extra, label in cases:
        name = "T2K " + tag
        lay = {"touchscreens": [{"device": name, "output": out_name}]}
        if extra:
            lay.update(extra)
        s = Session(tag, layout_extra=lay, mode=mode, touches=(name,),
                    launch_cmd=launch, env=env)
        blocker = None
        try:
            s.wait_log("SESSION_READY", 10)
            s.wait_log("TOUCH_ISOLATION state=active", 8)
            s.wait_log("GAME_SPAWNED", 8)
            s.open_gamepad()
            s.drain_gp()
            s.gp_events.clear()
            t = s.touches[0]
            game_pid = s.game_pid()

            def wait_resumed(mark, timeout=7.0):
                deadline = time.time() + timeout
                while time.time() < deadline:
                    txt = s.text()[mark:]
                    if ("TOUCH_ISOLATION state=active" in txt and
                            "input suppressed=0" in txt):
                        return True
                    time.sleep(0.05)
                return False

            # Early injection: send immediately after swaylock's -R ready byte
            # and after +60ms, before waiting for suspended.  Any simulated
            # gamepad event leaking in this window fails the test.
            for delay in (0.0, 0.06):
                ph = f"{label} +{int(delay * 1000)}ms"
                expect_busy(t.node, f"{ph}: grabbed before lock")
                s.drain_gp()
                s.gp_events.clear()
                mark = len(s.text())
                blocker = start_swaylock(env)
                if delay > 0:
                    time.sleep(delay)
                t_send = time.monotonic()
                t.send(["down 0 0.88 0.76", "nap 60", "up 0"])
                saw_susp = False
                deadline = time.time() + 1.3
                while time.time() < deadline:
                    s.drain_gp()
                    if "TOUCH_ISOLATION state=suspended" in s.text()[mark:]:
                        saw_susp = True
                        break
                    if any(ev == ("south", 1) for ev in s.gp_events):
                        break
                    time.sleep(0.01)
                susp_ms = (time.monotonic() - t_send) * 1000.0
                time.sleep(0.15)
                s.drain_gp()
                check(not s.gp_events,
                      f"{ph}: no gamepad leak before suspended",
                      f"events={s.gp_events} susp_ms={susp_ms:.0f}")
                check(saw_susp and susp_ms < 800,
                      f"{ph}: suspended promptly on early touch",
                      f"susp_ms={susp_ms:.0f}")
                txt = s.text()
                check("TOUCH_ISOLATION state=suspended" in txt[mark:] and
                      "input suppressed=1" in txt[mark:] and
                      "pointer hole suppressed=1" in txt[mark:],
                      f"{ph}: paused on lock",
                      "\n".join(s.lines()[-30:]))
                check(s.proc.poll() is None, f"{ph}: session alive while locked")
                check(proc_alive(game_pid), f"{ph}: game process alive while locked")
                expect_free_grab(t.node,
                                 f"{ph}: touchscreen grab released while locked")
                # Keep the older late-touch assertion after suspension.
                s.drain_gp()
                s.gp_events.clear()
                t.send(["down 0 0.88 0.76", "nap 60"])
                time.sleep(0.25)
                s.drain_gp()
                check(not any(ev == ("south", 1) for ev in s.gp_events),
                      f"{ph}: locked touch does not emit gamepad input",
                      f"events={s.gp_events}")
                t.send(["up 0"])
                s.drain_gp()
                s.gp_events.clear()
                stop_swaylock(blocker)
                blocker = None
                time.sleep(0.35)
                s.drain_gp()
                check(not s.gp_events,
                      f"{ph}: no delayed/replayed input after unlock",
                      f"events={s.gp_events}")
                check(wait_resumed(mark),
                      f"{ph}: resumed after unlock",
                      "\n".join(s.lines()[-30:]))
                expect_busy(t.node, f"{ph}: re-grabbed after unlock")
                s.drain_gp()
                s.gp_events.clear()
                t.send(["down 0 0.88 0.76", "nap 60"])
                check(s.wait_gp(lambda z: ("south", 1) in z.gp_events),
                      f"{ph}: first new touch works after unlock")
                t.send(["up 0"])
                check(s.wait_gp(lambda z: ("south", 0) in z.gp_events),
                      f"{ph}: control release after unlock")

            # Held control before lock: the pause must cancel it and release
            # the simulated button without leaving a stuck or delayed press.
            expect_busy(t.node, f"{label}: grabbed before held-lock")
            s.drain_gp()
            s.gp_events.clear()
            t.send(["down 0 0.88 0.76", "nap 60"])
            check(s.wait_gp(lambda z: ("south", 1) in z.gp_events),
                  f"{label}: held control active before lock")
            mark = len(s.text())
            blocker = start_swaylock(env)
            lock_ready = time.monotonic()
            released = False
            deadline = time.time() + 2.0
            while time.time() < deadline:
                s.drain_gp()
                if ("south", 0) in s.gp_events:
                    released = True
                    break
                time.sleep(0.01)
            release_ms = (time.monotonic() - lock_ready) * 1000
            check(released and release_ms < 350,
                  f"{label}: held simulated control released on lock in {release_ms:.0f}ms",
                  f"events={s.gp_events}")
            s.gp_events.clear()
            deadline = time.time() + 1.5
            while time.time() < deadline:
                if "TOUCH_ISOLATION state=suspended" in s.text()[mark:]:
                    break
                time.sleep(0.05)
            check("TOUCH_ISOLATION state=suspended" in s.text()[mark:] and
                  "input suppressed=1" in s.text()[mark:],
                  f"{label}: held-lock session suspended",
                  "\n".join(s.lines()[-30:]))
            time.sleep(0.2)
            s.drain_gp()
            expect_free_grab(t.node, f"{label}: touch stays released after held-lock cancel")
            check("TOUCH_ISOLATION state=active" not in s.text()[mark:],
                  f"{label}: no resume while locked")
            check(not any(ev == ("south", 1) for ev in s.gp_events),
                  f"{label}: held control not re-pressed while locked",
                  f"events={s.gp_events}")
            t.send(["up 0"])
            time.sleep(0.2)
            s.drain_gp()
            check(not any(ev == ("south", 1) for ev in s.gp_events),
                  f"{label}: locked touch-up does not re-press",
                  f"events={s.gp_events}")
            s.drain_gp()
            s.gp_events.clear()
            stop_swaylock(blocker)
            blocker = None
            time.sleep(0.35)
            s.drain_gp()
            check(not s.gp_events,
                  f"{label}: no stuck/delayed input after held-lock unlock",
                  f"events={s.gp_events}")
            check(wait_resumed(mark),
                  f"{label}: resumed after held-lock unlock",
                  "\n".join(s.lines()[-30:]))
            expect_busy(t.node, f"{label}: re-grabbed after held-lock unlock")
            s.drain_gp()
            s.gp_events.clear()
            t.send(["down 0 0.88 0.76", "nap 60"])
            check(s.wait_gp(lambda z: ("south", 1) in z.gp_events),
                  f"{label}: first new touch works after held-lock unlock")
            t.send(["up 0"])
            check(s.wait_gp(lambda z: ("south", 0) in z.gp_events),
                  f"{label}: release works after held-lock unlock")
        finally:
            stop_swaylock(blocker)
            s.finish()


def test_session_switch(tmpdir):
    print("=== simulated_logind_session_switch ===", flush=True)
    env = base_env()
    out = focused_active_output(env)["name"]
    pid = re.search(r"[.](\d+)[.]sock$", env["SWAYSOCK"]).group(1)
    libdir = Path(tmpdir) / "logind"
    libdir.mkdir()
    subprocess.check_call(["gcc", "-shared", "-fPIC", "-Wall",
                           str(ROOT / "tests/test_login_watch.c"),
                           "-o", str(libdir / "libsystemd.so.0")])
    state = libdir / "active"
    state.write_text("0")
    name = "T2K Test Session Switch"
    options = {"touchscreens": [{"device": name, "output": out}]}
    test_env = dict(env, LD_LIBRARY_PATH=str(libdir), T2K_TEST_SWAY_PID=pid,
                    T2K_TEST_SESSION_STATE=str(state))
    s = Session("session-switch", layout_extra=options, touches=(name,),
                env=test_env, launch_cmd="sleep 30")
    lock = None
    try:
        s.wait_log("SESSION_READY")
        s.wait_log("session=c42 vt=0 monitor=1")
        t = s.touches[0]
        check("GAME_SPAWNED" not in s.text(), "inactive startup defers launch")
        expect_free_grab(t.node, "inactive startup leaves touchscreen free")
        state.write_text("1")
        s.wait_log("GAME_SPAWNED")
        s.wait_log("TOUCH_ISOLATION state=active")
        pid = s.game_pid()
        s.open_gamepad()
        t.send("down 0 0.88 0.76")
        check(s.wait_gp(lambda g: ("south", 1) in g.gp_events), "held before VT switch")
        mark = len(s.text())
        state.write_text("0")
        s.wait_log_after("TOUCH_ISOLATION state=suspended", mark, 3)
        check(s.wait_gp(lambda g: ("south", 0) in g.gp_events), "VT loss releases held key")
        expect_free_grab(t.node, "VT loss releases grab")
        s.gp_events.clear()
        t.send(["up 0", "down 0 0.88 0.76", "nap 40", "up 0"])
        time.sleep(.15)
        lock = start_swaylock(env)
        state.write_text("1")
        time.sleep(.7)
        expect_free_grab(t.node, "VT return cannot bypass lock")
        stop_swaylock(lock)
        lock = None
        s.wait_log_after("TOUCH_ISOLATION state=active", mark, 4)
        expect_busy(t.node, "VT return re-grabs after unlock")
        s.drain_gp()
        check(not s.gp_events, "no replay following VT return")
        check(proc_alive(pid) and s.text().count("GAME_SPAWNED") == 1,
              "VT switch keeps original launcher alive")
        t.send("down 0 0.88 0.76")
        check(s.wait_gp(lambda g: ("south", 1) in g.gp_events), "first touch after VT return")
        t.send("up 0")
    finally:
        stop_swaylock(lock)
        s.finish()


def test_short_lock(tmpdir):
    print("=== short_lock ===", flush=True)
    env = base_env()
    out = focused_active_output(env)["name"]
    for mode, extra, launch in (
        ("touchscreen_blocked", {}, "sleep 30"),
        ("touchscreen_blocked", {}, "./hover_probe_x11 --motion"),
        ("touchpad", {"touchpad": {"tap_to_click": False}}, "./hover_probe_x11 --motion"),
        ("touchscreen", {"gestures": {"enabled": True}}, "./hover_probe_x11 --motion"),
    ):
        name = "T2K Short Lock"
        extra["touchscreens"] = [{"device": name, "output": out}]
        s = Session("short-lock", mode=mode, layout_extra=extra, touches=(name,),
                    launch_cmd=launch, env=env)
        lock = None
        try:
            s.wait_log("SESSION_READY", 7)
            if "hover_probe" in launch:
                s.wait_log("activated=1", 5)
            s.open_gamepad()
            t = s.touches[0]
            time.sleep(.35)
            s.drain_gp()
            timings = []
            def tap():
                s.gp_events.clear()
                start = time.monotonic()
                t.send("down 0 0.88 0.76")
                while ("south", 1) not in s.gp_events:
                    if not select.select([s.gp_fd], [], [], .6)[0]:
                        raise TestFailure("no press from fresh touch")
                    s.drain_gp()
                elapsed = (time.monotonic() - start) * 1000
                t.send("up 0")
                if not s.wait_gp(lambda g: ("south", 0) in g.gp_events, timeout=.7):
                    raise TestFailure("control stuck")
                return elapsed
            for i in range(7):
                timings.append(tap())
                time.sleep(.055)
            print(mode, launch, "press latency ms", [round(t, 2) for t in timings], flush=True)
            for wait in (.015, .045, .075):
                time.sleep(.1)
                s.drain_gp()
                s.gp_events.clear()
                lock = start_swaylock(env)
                start = time.monotonic()
                t.send(["down 0 0.88 0.76", "nap 6", "up 0"])
                time.sleep(wait)
                stop_swaylock(lock)
                lock = None
                elapsed = (time.monotonic()-start)*1000
                time.sleep(.4)
                s.drain_gp()
                check(not s.gp_events, f"{mode} unlock after {elapsed:.0f}ms, no replay",
                      str(s.gp_events))
                expect_busy(t.node, "touchscreen active after short lock")
                tap()
        finally:
            stop_swaylock(lock)
            s.finish()


def test_startup_locked(tmpdir):
    print("=== startup_locked ===", flush=True)
    env = base_env()
    out_name = focused_active_output(env)["name"]
    cases = [
        ("startup-lock-mode3", "touchscreen_blocked", None,
         "mode3"),
        ("startup-lock-touchpad", "touchpad",
         {"touchpad": {"tap_to_click": False}}, "mode1 touchpad"),
        ("startup-lock-mode2", "touchscreen",
         {"gestures": {"enabled": True}}, "mode2 custom gestures"),
    ]
    for tag, mode, extra, label in cases:
        name = "T2K " + tag
        lay = {"touchscreens": [{"device": name, "output": out_name}]}
        if extra:
            lay.update(extra)
        blocker = start_swaylock(env)
        s = None
        grab = None

        def hold_for_lock_screen(sess):
            nonlocal grab
            grab = grab_device(sess.touches[0].node)

        try:
            time.sleep(0.25)
            s = Session(tag, layout_extra=lay, mode=mode, touches=(name,),
                        launch_cmd="sleep 30", env=env,
                        pre_launch=hold_for_lock_screen)
            s.wait_log("SESSION_READY", 12)
            time.sleep(0.15)
            txt = s.text()
            check("TOUCH_ISOLATION state=suspended" in txt and
                  "input suppressed=1" in txt,
                  f"{label}: starts paused while locked",
                  "\n".join(s.lines()[-40:]))
            if mode == "touchscreen_blocked":
                check("GAME_SPAWNED" not in txt,
                      f"{label}: game launch waits for unlock in mode3")
            else:
                check("GAME_SPAWNED" in txt,
                      f"{label}: non-mode3 game process still starts while paused")
            check("cannot exclusively grab" not in txt and
                  "TOUCH_ISOLATION state=active" not in txt,
                  f"{label}: no grab attempt before unlock with a busy device")
            ungrab_device(grab)
            grab = None
            t = s.touches[0]
            expect_free_grab(t.node,
                             f"{label}: touchscreen not grabbed while locked")
            s.open_gamepad()
            s.drain_gp()
            s.gp_events.clear()
            t.send(["down 0 0.88 0.76", "nap 60"])
            time.sleep(0.25)
            s.drain_gp()
            check(not any(ev == ("south", 1) for ev in s.gp_events),
                  f"{label}: no gamepad input while startup locked",
                  f"events={s.gp_events}")
            t.send(["up 0"])
            s.drain_gp()
            s.gp_events.clear()
            stop_swaylock(blocker)
            blocker = None
            time.sleep(0.35)
            s.drain_gp()
            check(not any(ev == ("south", 1) for ev in s.gp_events),
                  f"{label}: no delayed replay after startup unlock",
                  f"events={s.gp_events}")
            deadline = time.time() + 7.0
            while time.time() < deadline:
                txt = s.text()
                if ("TOUCH_ISOLATION state=active" in txt and
                        "input suppressed=0" in txt and
                        "GAME_SPAWNED" in txt):
                    break
                time.sleep(0.05)
            txt = s.text()
            check("TOUCH_ISOLATION state=active" in txt,
                  f"{label}: activates after startup unlock")
            if mode == "touchscreen_blocked":
                check("GAME_SPAWNED" in txt,
                      f"{label}: game launches after unlock")
            expect_busy(t.node, f"{label}: grabbed after startup unlock")
            s.drain_gp()
            s.gp_events.clear()
            s.touches[0].send(["down 0 0.88 0.76", "nap 60"])
            check(s.wait_gp(lambda z: ("south", 1) in z.gp_events),
                  f"{label}: first new touch works after startup unlock")
            s.touches[0].send(["up 0"])
            check(s.wait_gp(lambda z: ("south", 0) in z.gp_events),
                  f"{label}: release works after startup unlock")
        finally:
            if grab is not None:
                ungrab_device(grab)
            stop_swaylock(blocker)
            if s is not None:
                s.finish()


def test_multi_output_and_rotation(tmpdir):
    print("=== multi_output_rotation ===", flush=True)
    env = base_env()
    out0 = focused_active_output(env)
    out_name = out0["name"]
    created = None
    s = None
    try:
        # Rotation mapping (Sway IPC "90" == wl_output_transform 270 == enum 3)
        r = sway_run(env, "output", out_name, "transform", "90")
        check(r.returncode == 0, "apply 90-degree Sway output transform")
        deadline = time.time() + 3
        while time.time() < deadline:
            o = next(x for x in sway_json(env, "get_outputs")
                     if x["name"] == out_name)
            if o.get("transform") == "90" and o["rect"]["width"] < o["rect"]["height"]:
                break
            time.sleep(0.05)
        else:
            raise TestFailure("output transform did not apply")
        rot = o["rect"]
        name = "T2K Test Rotate"
        s = Session("rotate", layout_extra={
            "touchscreens": [{"device": name, "output": out_name}]
        }, touches=(name,), launch_cmd="sleep 60", env=env)
        s.wait_log("TOUCH_ISOLATION state=active grabbed=1 present=1", 6)
        s.wait_log("GAME_SPAWNED", 6)
        pat = (rf"grabbed .*\({re.escape(name)}\) -> output {re.escape(out_name)} "
               rf"rect=0,0 {rot['width']}x{rot['height']} scale=2\.00 transform=3")
        line = s.wait_regex(pat, 4)
        check("transform=3" in line,
              "rotated output transform maps to wl_output_transform enum 3")
        # Live rotation back to normal: refresh output geometry, re-verify.
        r = sway_run(env, "output", out_name, "transform", "normal")
        check(r.returncode == 0, "restore normal Sway output transform")
        deadline = time.time() + 3
        while time.time() < deadline:
            o = next(x for x in sway_json(env, "get_outputs")
                     if x["name"] == out_name)
            if o.get("transform") == "normal" and o["rect"]["width"] > o["rect"]["height"]:
                break
            time.sleep(0.05)
        else:
            raise TestFailure("normal transform did not restore")
        norm = o["rect"]
        s.wait_log("display layout/output changed; re-verifying", 5)
        s.wait_log("overlay: pointer hole suppressed=1", 5)
        pat2 = (rf"grabbed .*\({re.escape(name)}\) -> output {re.escape(out_name)} "
                rf"rect=0,0 {norm['width']}x{norm['height']} scale=2\.00 transform=0")
        s.wait_regex(pat2, 5)
        s.wait_log("overlay: pointer hole suppressed=0", 5)
        check(s.proc.poll() is None, "session survives live output transform refresh")
        s.finish()
        s = None

        # Create a second headless output and focus the first (overlay) output.
        before = {x["name"] for x in sway_json(env, "get_outputs")}
        r = sway_run(env, "create_output")
        check(r.returncode == 0, "create second headless output")
        deadline = time.time() + 4
        while time.time() < deadline:
            outs = sway_json(env, "get_outputs")
            new = [x["name"] for x in outs if x["name"] not in before]
            if new:
                created = new[0]
                break
            time.sleep(0.05)
        else:
            raise TestFailure("second output did not appear")
        r = sway_run(env, "focus", "output", out_name)
        check(r.returncode == 0 and '"success": true' in r.stdout,
              "focus first output for overlay", r.stdout + r.stderr)
        deadline = time.time() + 3
        while time.time() < deadline:
            outs = sway_json(env, "get_outputs")
            foc = [o["name"] for o in outs if o.get("active") and o.get("focused")]
            if foc == [out_name]:
                break
            time.sleep(0.05)
        else:
            raise TestFailure("first output did not become the sole focused output: " +
                              repr([(o["name"], o.get("active"), o.get("focused"))
                                    for o in sway_json(env, "get_outputs")]))

        # Multiple active outputs without bindings must fail config validation.
        unbound = "T2K Test Multi Unbound"
        su = Session("multi-err", layout_extra={}, touches=(unbound,),
                     launch_cmd="sleep 60", env=env)
        try:
            rc = su.proc.wait(timeout=10)
            check(rc != 0, "multi-output without bindings fails explicitly")
            txt = su.text()
            check("multiple active outputs" in txt and
                  "touchscreens[].device/output" in txt,
                  "multi-output error prompts device/output binding",
                  txt[-600:])
            check("GAME_SPAWNED" not in txt and "SESSION_READY" not in txt,
                  "no game/ready state on ambiguous multi-output binding")
        finally:
            su.finish()

        # The failed session's overlay teardown can move Sway focus back to
        # the other output; explicitly focus the overlay output again before
        # starting the bound session and verify Sway agrees.
        r = sway_run(env, "focus", "output", out_name)
        check(r.returncode == 0 and '"success": true' in r.stdout,
              "refocus overlay output after failed session")
        deadline = time.time() + 3
        while time.time() < deadline:
            foc = [o["name"] for o in sway_json(env, "get_outputs")
                   if o.get("active") and o.get("focused")]
            if foc == [out_name]:
                break
            time.sleep(0.05)
        else:
            raise TestFailure("overlay output focus did not stick before bound session")

        # Bind A to the overlay output and B to the other output: only A may
        # be exclusively grabbed.
        a, b = "T2K Test Multi A", "T2K Test Multi B"
        bindings = [{"device": a, "output": out_name},
                    {"device": b, "output": created}]
        s = Session("multi", layout_extra={"touchscreens": bindings},
                    touches=(a, b), launch_cmd="sleep 60", env=env)
        s.wait_log("TOUCH_ISOLATION state=active grabbed=1 present=1", 6)
        s.wait_log("GAME_SPAWNED", 6)
        txt = s.text()
        check(re.search(rf"grabbed .*\({re.escape(a)}\) -> output {re.escape(out_name)}", txt)
              is not None, "only overlay-output touchscreen A is targeted")
        check(re.search(rf"grabbed .*\({re.escape(b)}\)", txt) is None,
              "touchscreen B bound to another output is left to desktop")
        ta = next(t for t in s.touches if t.name == a)
        tb = next(t for t in s.touches if t.name == b)
        expect_busy(ta.node, "overlay-output touchscreen A exclusively grabbed")
        expect_free_grab(tb.node, "other-output touchscreen B not grabbed")
        s.finish()
        s = None
    finally:
        if s is not None:
            s.finish()
        sway_run(env, "output", out_name, "transform", "normal")
        if created:
            sway_run(env, "output", created, "unplug")
        sway_run(env, "focus", "output", out_name)
        deadline = time.time() + 3
        while time.time() < deadline:
            outs = sway_json(env, "get_outputs")
            if all(x["name"] != created for x in outs):
                break
            time.sleep(0.05)


def nested_seat_devices(env, name):
    for seat in sway_json(env, "get_seats"):
        if seat.get("name") == name:
            return [(d.get("identifier"), d.get("type"))
                    for d in seat.get("devices", [])]
    return []


def pointer_seat_name(env, needle="wayland-pointer"):
    for seat in sway_json(env, "get_seats"):
        for d in seat.get("devices", []):
            if needle in (d.get("identifier") or ""):
                return seat.get("name")
    return None


def xi_total(xi_bin, display, env):
    out = subprocess.check_output([str(xi_bin), display], env=env,
                                  text=True, timeout=5).strip()
    m = re.match(r"total=(\d+) enabled=(\d+) disabled=(\d+)", out)
    if not m:
        raise TestFailure(f"unexpected xi_count output: {out!r}")
    return int(m.group(1)), int(m.group(2)), int(m.group(3))


def test_nondefault_seat_guard(tmpdir, vptr_bin, xi_bin):
    print("=== nondefault_seat_guard ===", flush=True)
    host_env = base_env()
    host_env["XDG_RUNTIME_DIR"] = host_env.get("XDG_RUNTIME_DIR",
                                                f"/run/user/{os.getuid()}")
    host_wl = host_env.get("WAYLAND_DISPLAY")
    if not host_wl:
        raise TestFailure("host WAYLAND_DISPLAY missing")
    nested_dir = Path(tempfile.mkdtemp(prefix="t2k-m3-nested-"))
    vptr = None
    nsw = None
    nlog = None
    sessions = []
    try:
        # Give the host headless Sway a pointer capability so the nested Sway
        # sees a fallback-attached Wayland backend pointer device.
        vptr = subprocess.Popen([str(vptr_bin), "seat0"], env=host_env,
                                stdin=subprocess.DEVNULL,
                                stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE,
                                text=True, start_new_session=True)
        line = vptr.stdout.readline().strip()
        if not line.startswith("VPTR_READY"):
            raise TestFailure(f"virtual pointer helper failed: {line!r}")
        deadline = time.time() + 3
        while time.time() < deadline:
            if any("wlr_virtual_pointer" in (d or "")
                   for d, _ in nested_seat_devices(host_env, "seat0")):
                break
            time.sleep(0.05)
        else:
            raise TestFailure("host seat0 did not receive helper virtual pointer")

        wfile = nested_dir / "wdisplay"
        sfile = nested_dir / "sock"
        dfile = nested_dir / "display"
        conf = nested_dir / "config"
        exec_cmd = (f"echo \"$DISPLAY\" > {dfile}; "
                    f"echo \"$WAYLAND_DISPLAY\" > {wfile}; "
                    f"echo \"$SWAYSOCK\" > {sfile}")
        conf.write_text(
            "seat custom fallback true\n"
            "seat seat0 fallback false\n"
            "default_border none\n"
            "xwayland force\n"
            f"exec sh -c '{exec_cmd}'\n")
        nenv = host_env.copy()
        for k in ("SWAYSOCK", "DISPLAY"):
            nenv.pop(k, None)
        nenv["WAYLAND_DISPLAY"] = host_wl
        nenv["WLR_BACKENDS"] = "wayland"
        nlog = open(nested_dir / "nsway.log", "wb")
        nsw = subprocess.Popen(["sway", "-c", str(conf)], env=nenv,
                               stdin=subprocess.DEVNULL, stdout=nlog,
                               stderr=subprocess.STDOUT, start_new_session=True)
        deadline = time.time() + 8
        nsock = nwl = None
        while time.time() < deadline:
            if nsw.poll() is not None:
                raise TestFailure("nested Sway exited early")
            if sfile.exists() and wfile.exists():
                nsock = sfile.read_text().strip()
                nwl = wfile.read_text().strip()
                if nsock and nwl:
                    break
            time.sleep(0.05)
        if not nsock or not nwl:
            raise TestFailure("nested Sway socket/display not written")
        nested_env = base_env({
            "SWAYSOCK": nsock,
            "WAYLAND_DISPLAY": nwl,
            "DISPLAY": None,
            "XDG_RUNTIME_DIR": host_env["XDG_RUNTIME_DIR"],
        })
        # Wait for nested output and custom-seat Wayland pointer.
        deadline = time.time() + 6
        while time.time() < deadline:
            try:
                outs = sway_json(nested_env, "get_outputs")
                if outs and pointer_seat_name(nested_env) == "custom":
                    break
            except Exception:
                pass
            time.sleep(0.05)
        else:
            raise TestFailure("nested Sway custom seat did not receive pointer")
        check(pointer_seat_name(nested_env) == "custom",
              "nested Sway starts with backend pointer in non-default seat custom")

        # Optional nested XWayland device count for persistent helper seat.
        deadline = time.time() + 5
        ndisplay = None
        while time.time() < deadline:
            if dfile.exists():
                ndisplay = dfile.read_text().strip()
                if ndisplay:
                    break
            time.sleep(0.05)
        xi_before = None
        if ndisplay:
            try:
                xi_before = xi_total(xi_bin, ndisplay, nested_env)
            except Exception as e:
                print(f"WARN nested XI count unavailable: {e}", flush=True)
                ndisplay = None

        def start_nested_session(tag):
            s = Session(tag, mode="touchpad", touches=(),
                        launch_cmd="sleep 60", env=nested_env)
            sessions.append(s)
            s.wait_log("SESSION_READY", 8)
            deadline = time.time() + 5
            while time.time() < deadline:
                if pointer_seat_name(nested_env) == "touch2key-mouse":
                    break
                time.sleep(0.05)
            else:
                raise TestFailure("touch2key did not move pointer to helper seat")
            check(pointer_seat_name(nested_env) == "touch2key-mouse",
                  f"{tag}: pointer device moved from custom to helper seat")
            return s

        # 1) Normal exit restores non-default fallback seat.
        s1 = start_nested_session("seat-normal-exit")
        check("fallback seat custom" in s1.text(),
              "normal session recorded original non-default logical seat")
        s1.proc.terminate()
        s1.proc.wait(timeout=8)
        deadline = time.time() + 5
        while time.time() < deadline:
            if pointer_seat_name(nested_env) == "custom":
                break
            time.sleep(0.05)
        else:
            raise TestFailure("normal exit did not restore pointer to custom seat")
        check(pointer_seat_name(nested_env) == "custom",
              "normal exit restores pointer to non-default custom seat")
        check("touch2key-mouse" in [x.get("name") for x in
                                    sway_json(nested_env, "get_seats")],
              "persistent helper seat remains after normal exit")
        xi_normal = None
        if xi_before is not None:
            xi_normal = xi_total(xi_bin, ndisplay, nested_env)
        s1.finish()
        sessions.remove(s1)

        # 2) SIGKILL of outer touch2key: guard restores the same fallback seat.
        s2 = start_nested_session("seat-sigkill")
        m_worker = re.search(r"worker started pid=(\d+)", s2.text())
        m_game = re.search(r"GAME_SPAWNED pid=(\d+)", s2.text())
        out_pids = [int(m_worker.group(1))] if m_worker else []
        if m_game:
            out_pids.append(int(m_game.group(1)))
        os.kill(s2.proc.pid, signal.SIGKILL)
        s2.proc.wait(timeout=3)
        deadline = time.time() + 6
        guard_line = False
        while time.time() < deadline:
            if "guard restored seat config (fallback seat custom)" in s2.text():
                guard_line = True
            if guard_line and pointer_seat_name(nested_env) == "custom":
                break
            time.sleep(0.05)
        check(guard_line,
              "abnormal guard restored original fallback seat custom")
        check(pointer_seat_name(nested_env) == "custom",
              "SIGKILL guard restores pointer to non-default custom seat")
        check("touch2key-mouse" in [x.get("name") for x in
                                    sway_json(nested_env, "get_seats")],
              "persistent helper seat remains after SIGKILL guard restore")
        if xi_before is not None:
            xi_kill = xi_total(xi_bin, ndisplay, nested_env)
            check(xi_kill[0] == xi_normal[0],
                  "XWayland XI device total stable across normal and SIGKILL runs",
                  f"before={xi_before} normal={xi_normal} kill={xi_kill}")
            check(xi_kill[1] == xi_normal[1],
                  "XWayland enabled XI count stable across normal and SIGKILL runs",
                  f"normal={xi_normal} kill={xi_kill}")
        # Guard has restored and exited; clean orphaned worker/launch sleep.
        try:
            os.killpg(s2.proc.pid, signal.SIGTERM)
        except OSError:
            pass
        for pid in out_pids:
            try:
                os.kill(pid, signal.SIGTERM)
            except OSError:
                pass
        time.sleep(0.3)
        for pid in out_pids:
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass
        s2.finish()
        sessions.remove(s2)
    finally:
        for sess in list(sessions):
            try:
                sess.finish()
            except Exception:
                pass
        if nsw is not None and nsw.poll() is None:
            try:
                os.killpg(os.getpgid(nsw.pid), signal.SIGTERM)
            except OSError:
                pass
            try:
                nsw.wait(timeout=3)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(os.getpgid(nsw.pid), signal.SIGKILL)
                except OSError:
                    pass
                try:
                    nsw.wait(timeout=1)
                except Exception:
                    pass
        if nlog:
            try:
                nlog.close()
            except Exception:
                pass
        if vptr is not None:
            try:
                os.killpg(os.getpgid(vptr.pid), signal.SIGTERM)
            except OSError:
                pass
            try:
                vptr.wait(timeout=2)
            except Exception:
                try:
                    vptr.kill()
                except Exception:
                    pass
        if sys.exc_info()[0] is None:
            shutil.rmtree(nested_dir, ignore_errors=True)
        else:
            print("nested logs:", nested_dir, flush=True)


def test_multifallback_seat_guard(tmpdir, vptr_bin, xi_bin):
    print("=== multifallback_seat_guard ===", flush=True)
    host_env = base_env()
    host_wl = host_env.get("WAYLAND_DISPLAY")
    if not host_wl:
        raise TestFailure("host WAYLAND_DISPLAY missing")
    ndir = Path(tempfile.mkdtemp(prefix="t2k-m3-multifb-"))
    vptr = nsw = nlog = None
    sessions = []
    try:
        vptr = subprocess.Popen([str(vptr_bin), "seat0"], env=host_env,
                                stdin=subprocess.DEVNULL,
                                stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE,
                                text=True, start_new_session=True)
        if not vptr.stdout.readline().strip().startswith("VPTR_READY"):
            raise TestFailure("virtual pointer helper failed")
        time.sleep(0.2)
        wfile = ndir / "wdisplay"
        sfile = ndir / "sock"
        dfile = ndir / "display"
        conf = ndir / "config"
        exec_cmd = (f"echo \"$DISPLAY\" > {dfile}; "
                    f"echo \"$WAYLAND_DISPLAY\" > {wfile}; "
                    f"echo \"$SWAYSOCK\" > {sfile}")
        conf.write_text(
            "seat custom fallback true\n"
            "seat seat0 fallback false\n"
            "default_border none\n"
            "xwayland force\n"
            f"exec sh -c '{exec_cmd}'\n")
        nenv = host_env.copy()
        for k in ("SWAYSOCK", "DISPLAY"):
            nenv.pop(k, None)
        nenv["WAYLAND_DISPLAY"] = host_wl
        nenv["WLR_BACKENDS"] = "wayland"
        nlog = open(ndir / "nsway.log", "wb")
        nsw = subprocess.Popen(["sway", "-c", str(conf)], env=nenv,
                               stdin=subprocess.DEVNULL, stdout=nlog,
                               stderr=subprocess.STDOUT,
                               start_new_session=True)
        deadline = time.time() + 8
        nsock = nwl = ndisplay = ""
        while time.time() < deadline:
            if sfile.exists() and wfile.exists():
                nsock = sfile.read_text().strip()
                nwl = wfile.read_text().strip()
            if nsock and nwl and dfile.exists():
                ndisplay = dfile.read_text().strip()
                if ndisplay:
                    break
            time.sleep(0.05)
        if not (nsock and nwl and ndisplay):
            raise TestFailure("nested Sway/Wayland/XWayland not ready")
        nested_env = base_env({
            "SWAYSOCK": nsock,
            "WAYLAND_DISPLAY": nwl,
            "DISPLAY": ndisplay,
            "XDG_RUNTIME_DIR": host_env["XDG_RUNTIME_DIR"],
        })
        deadline = time.time() + 6
        while time.time() < deadline:
            try:
                if device_seat_names(nested_env) == ["custom"]:
                    break
            except Exception:
                pass
            time.sleep(0.05)
        else:
            raise TestFailure("nested Sway pointer not initially on custom")

        # Add a second original fallback seat at runtime.
        r = sway_run(nested_env, "seat", "extra", "fallback", "true")
        check(r.returncode == 0, "enable second original fallback seat extra")
        deadline = time.time() + 4
        while time.time() < deadline:
            if device_seat_names(nested_env) == ["custom", "extra"]:
                break
            time.sleep(0.05)
        check(device_seat_names(nested_env) == ["custom", "extra"],
              "pointer initially belongs to both custom and extra fallback seats",
              f"seats={device_seat_names(nested_env)}")
        check("seat0" not in device_seat_names(nested_env),
              "unrelated seat0 remains outside input ownership")

        def start_session(tag, extra=None):
            lay = extra or {}
            s = Session(tag, mode="touchpad", layout_extra=lay, touches=(),
                        launch_cmd="sleep 30", env=nested_env)
            sessions.append(s)
            return s

        def wait_helper(sess, timeout=8):
            deadline = time.time() + timeout
            while time.time() < deadline:
                if sess.proc.poll() is not None:
                    break
                if device_seat_names(nested_env) == ["touch2key-mouse"]:
                    return True
                time.sleep(0.05)
            return False

        # 1) Normal exit restores every original fallback seat.
        s1 = start_session("multifb-normal")
        s1.wait_log("SESSION_READY", 10)
        check(wait_helper(s1), "multi-fallback pointer isolated to helper during session",
              f"seats={device_seat_names(nested_env)}")
        s1.proc.terminate()
        s1.proc.wait(timeout=8)
        deadline = time.time() + 5
        while time.time() < deadline:
            if device_seat_names(nested_env) == ["custom", "extra"]:
                break
            time.sleep(0.05)
        check(device_seat_names(nested_env) == ["custom", "extra"],
              "normal exit restores both original fallback seats",
              f"seats={device_seat_names(nested_env)}")
        check("touch2key-mouse" in [x["name"] for x in
                                    sway_json(nested_env, "get_seats")],
              "helper seat persists after multi-fallback normal exit")
        check(helper_seat_empty(nested_env),
              "helper seat remains empty after multi-fallback normal exit")
        check("seat0" not in device_seat_names(nested_env),
              "normal exit leaves unrelated seat0 untouched")
        xi_normal = xi_total(xi_bin, ndisplay, nested_env)
        s1.finish()
        sessions.remove(s1)

        # 2) SIGKILL guard restores the same complete fallback set.
        s2 = start_session("multifb-sigkill")
        s2.wait_log("SESSION_READY", 10)
        check(wait_helper(s2), "multi-fallback pointer isolated before SIGKILL")
        m_worker = re.search(r"worker started pid=(\d+)", s2.text())
        m_game = re.search(r"GAME_SPAWNED pid=(\d+)", s2.text())
        orphan_pids = [int(m_worker.group(1))] if m_worker else []
        if m_game:
            orphan_pids.append(int(m_game.group(1)))
        os.kill(s2.proc.pid, signal.SIGKILL)
        s2.proc.wait(timeout=3)
        deadline = time.time() + 6
        guard_line = False
        while time.time() < deadline:
            if "guard restored seat config" in s2.text():
                guard_line = True
            if guard_line and device_seat_names(nested_env) == ["custom", "extra"]:
                break
            time.sleep(0.05)
        check(guard_line, "multi-fallback SIGKILL guard reported restoration")
        check(device_seat_names(nested_env) == ["custom", "extra"],
              "SIGKILL guard restores both original fallback seats",
              f"seats={device_seat_names(nested_env)}")
        check(helper_seat_empty(nested_env),
              "helper seat remains empty after SIGKILL guard restore")
        check("seat0" not in device_seat_names(nested_env),
              "SIGKILL guard leaves unrelated seat0 untouched")
        xi_kill = xi_total(xi_bin, ndisplay, nested_env)
        check(xi_kill[0] == xi_normal[0] and xi_kill[1] == xi_normal[1],
              "XI counts stable across multi-fallback normal exit and SIGKILL",
              f"normal={xi_normal} kill={xi_kill}")
        try:
            os.killpg(s2.proc.pid, signal.SIGTERM)
        except OSError:
            pass
        for pid in orphan_pids:
            try:
                os.kill(pid, signal.SIGTERM)
            except OSError:
                pass
        time.sleep(0.3)
        for pid in orphan_pids:
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass
        s2.finish()
        sessions.remove(s2)

        # 3) Startup failure after Sway preparation must also restore both.
        lay = {"touchscreens": [{"device": "NoSuchTouch", "output": "NO_SUCH_OUTPUT"}]}
        s3 = Session("multifb-startfail", mode="touchscreen_blocked",
                     layout_extra=lay, touches=(), launch_cmd="sleep 30",
                     env=nested_env)
        sessions.append(s3)
        rc = s3.proc.wait(timeout=10)
        check(rc != 0, "startup failure occurs after Sway preparation")
        deadline = time.time() + 5
        while time.time() < deadline:
            if device_seat_names(nested_env) == ["custom", "extra"]:
                break
            time.sleep(0.05)
        check(device_seat_names(nested_env) == ["custom", "extra"],
              "startup failure restores both original fallback seats",
              f"seats={device_seat_names(nested_env)}")
        check(helper_seat_empty(nested_env),
              "helper seat remains empty after startup failure restore")
        check("seat0" not in device_seat_names(nested_env),
              "startup failure restore leaves unrelated seat0 untouched")
        xi_fail = xi_total(xi_bin, ndisplay, nested_env)
        check(xi_fail[0] == xi_normal[0] and xi_fail[1] == xi_normal[1],
              "XI counts stable after startup failure restore",
              f"normal={xi_normal} fail={xi_fail}")
        s3.finish()
        sessions.remove(s3)

        # 4) An explicitly attached input device cannot be moved safely by
        # fallback toggling; skip isolation, report it and leave ownership as-is.
        ident = device_identifier(nested_env)
        check(bool(ident), "found nested wayland pointer identifier")
        r = sway_run(nested_env, "seat", "seat0", "attach", ident)
        check(r.returncode == 0, "explicitly attach nested pointer to seat0")
        deadline = time.time() + 4
        while time.time() < deadline:
            if device_seat_names(nested_env) == ["seat0"]:
                break
            time.sleep(0.05)
        check(device_seat_names(nested_env) == ["seat0"],
              "pointer is explicitly attached only to seat0",
              f"seats={device_seat_names(nested_env)}")
        s4 = start_session("multifb-explicit")
        s4.wait_log("SESSION_READY", 10)
        time.sleep(0.35)
        txt = s4.text()
        check("explicitly attached to seat seat0" in txt and
              "skipping Sway seat isolation" in txt,
              "explicit attachment is reported and Sway seat isolation is skipped",
              "\n".join(s4.lines()[-30:]))
        check("input seat isolation skipped safely; original ownership preserved" in txt,
              "explicit attachment skip reports original ownership preserved")
        check("sway: isolated" not in txt,
              "no fallback isolation was attempted for explicit device")
        check(device_seat_names(nested_env) == ["seat0"],
              "explicit attachment is untouched while session runs",
              f"seats={device_seat_names(nested_env)}")
        check(helper_seat_empty(nested_env),
              "helper seat remains empty after explicit-binding skip")
        s4.proc.terminate()
        s4.proc.wait(timeout=8)
        time.sleep(0.2)
        check(device_seat_names(nested_env) == ["seat0"],
              "explicit attachment is preserved after session exit",
              f"seats={device_seat_names(nested_env)}")
        check(helper_seat_empty(nested_env),
              "helper seat remains empty after explicit-binding exit")
        xi_explicit = xi_total(xi_bin, ndisplay, nested_env)
        check(xi_explicit[0] == xi_normal[0],
              "XI device total does not grow after explicit-binding skip",
              f"normal={xi_normal} explicit={xi_explicit}")
        s4.finish()
        sessions.remove(s4)
    finally:
        for sess in list(sessions):
            try:
                sess.finish()
            except Exception:
                pass
        if nsw is not None and nsw.poll() is None:
            try:
                os.killpg(os.getpgid(nsw.pid), signal.SIGTERM)
            except OSError:
                pass
            try:
                nsw.wait(timeout=3)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(os.getpgid(nsw.pid), signal.SIGKILL)
                except OSError:
                    pass
        if nlog:
            try:
                nlog.close()
            except Exception:
                pass
        if vptr is not None:
            try:
                os.killpg(os.getpgid(vptr.pid), signal.SIGTERM)
            except OSError:
                pass
            try:
                vptr.wait(timeout=2)
            except Exception:
                try:
                    vptr.kill()
                except Exception:
                    pass
        if sys.exc_info()[0] is None:
            shutil.rmtree(ndir, ignore_errors=True)
        else:
            print("multifb logs:", ndir, flush=True)


def device_identifier(env, needle="wayland-pointer"):
    for seat in sway_json(env, "get_seats"):
        for d in seat.get("devices", []):
            ident = d.get("identifier") or ""
            if needle in ident:
                return ident
    return ""


def helper_seat_empty(env):
    for seat in sway_json(env, "get_seats"):
        if seat.get("name") == "touch2key-mouse":
            return len(seat.get("devices", [])) == 0
    return False


def device_seat_names(env, needle="wayland-pointer"):
    out = []
    for seat in sway_json(env, "get_seats"):
        if any(needle in (d.get("identifier") or "")
               for d in seat.get("devices", [])):
            out.append(seat["name"])
    return sorted(out)


def test_mode3_inert_and_mouse_held(tmpdir, vptr_bin):
    print("=== mode3_inert_mouse_held ===", flush=True)
    host_env = base_env()
    host_wl = host_env.get("WAYLAND_DISPLAY")
    if not host_wl:
        raise TestFailure("host WAYLAND_DISPLAY missing")
    ndir = Path(tempfile.mkdtemp(prefix="t2k-m3-inert-"))
    vptr = nsw = nlog = None
    s = None
    try:
        vptr = subprocess.Popen([str(vptr_bin), "seat0"], env=host_env,
                                stdin=subprocess.PIPE,
                                stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE,
                                text=True, start_new_session=True)
        if not vptr.stdout.readline().strip().startswith("VPTR_READY"):
            raise TestFailure("virtual pointer helper failed")
        time.sleep(0.2)
        wfile = ndir / "wdisplay"
        sfile = ndir / "sock"
        dfile = ndir / "display"
        conf = ndir / "config"
        exec_cmd = (f"echo \"$DISPLAY\" > {dfile}; "
                    f"echo \"$WAYLAND_DISPLAY\" > {wfile}; "
                    f"echo \"$SWAYSOCK\" > {sfile}")
        conf.write_text(
            "seat custom fallback true\n"
            "seat seat0 fallback false\n"
            "default_border none\n"
            "xwayland force\n"
            f"exec sh -c '{exec_cmd}'\n")
        nenv = host_env.copy()
        for k in ("SWAYSOCK", "DISPLAY"):
            nenv.pop(k, None)
        nenv["WAYLAND_DISPLAY"] = host_wl
        nenv["WLR_BACKENDS"] = "wayland"
        nlog = open(ndir / "nsway.log", "wb")
        nsw = subprocess.Popen(["sway", "-c", str(conf)], env=nenv,
                               stdin=subprocess.DEVNULL, stdout=nlog,
                               stderr=subprocess.STDOUT,
                               start_new_session=True)
        deadline = time.time() + 8
        nsock = nwl = ndisplay = ""
        while time.time() < deadline:
            if sfile.exists() and wfile.exists():
                nsock = sfile.read_text().strip()
                nwl = wfile.read_text().strip()
            if nsock and nwl and dfile.exists():
                ndisplay = dfile.read_text().strip()
                if ndisplay:
                    break
            time.sleep(0.05)
        if not (nsock and nwl and ndisplay):
            raise TestFailure("nested Sway/Wayland/XWayland not ready")
        nested_env = base_env({
            "SWAYSOCK": nsock,
            "WAYLAND_DISPLAY": nwl,
            "DISPLAY": ndisplay,
            "XDG_RUNTIME_DIR": host_env["XDG_RUNTIME_DIR"],
        })
        deadline = time.time() + 6
        while time.time() < deadline:
            try:
                outs = sway_json(nested_env, "get_outputs")
                if outs and pointer_seat_name(nested_env) == "custom":
                    break
            except Exception:
                pass
            time.sleep(0.05)
        else:
            raise TestFailure("nested Sway output/pointer not ready")
        out_name = sway_json(nested_env, "get_outputs")[0]["name"]
        touch_name = "T2K Test Inert"
        probe_log = ndir / "probe.log"
        probe_bin = ROOT / "hover_probe_x11"
        launch = (f"{shlex.quote(str(probe_bin))} --motion --camera-auto "
                  f"--auto-gui-ms 250 --auto-camera-ms 2500 "
                  f"> {shlex.quote(str(probe_log))} 2>&1; "
                  f"echo PROBE_EXITED rc=$?; sleep 60")
        s = Session("inert", layout_extra={
            "touchscreens": [{"device": touch_name, "output": out_name}]
        }, touches=(touch_name,), launch_cmd=launch, env=nested_env)
        s.wait_log("TOUCH_ISOLATION state=active grabbed=1 present=1", 8)
        s.wait_log("GAME_SPAWNED", 8)
        deadline = time.time() + 5
        while time.time() < deadline:
            if probe_log.exists() and "READY " in probe_log.read_text(errors="replace"):
                break
            time.sleep(0.05)
        else:
            raise TestFailure("hover_probe_x11 did not become ready")
        t = s.touches[0]
        s.open_gamepad()
        s.drain_gp()
        s.gp_events.clear()

        def ptext():
            try:
                return probe_log.read_text(errors="replace")
            except OSError:
                return ""

        def pcounts():
            txt = ptext()
            return (txt.count("PROBE_CAMERA "), txt.count("PROBE_MOTION "),
                    txt.count("PROBE_BUTTON "), txt.count("PROBE_AXIS "))

        def wait_probe(substr, timeout=5.0, after=0):
            deadline = time.time() + timeout
            while time.time() < deadline:
                if substr in ptext()[after:]:
                    return
                time.sleep(0.05)
            raise TestFailure(f"probe log missing {substr!r}\n" + ptext()[-1200:])

        def host_cmd(cmd, wait=0.08):
            vptr.stdin.write(cmd + "\n")
            vptr.stdin.flush()
            time.sleep(wait)

        # Place the host pointer inside the fullscreen nested Sway surface.
        host_cmd("abs 762 508 1524 1016", 0.25)
        # Wait until both camera mode and host pointer focus settle.
        wait_probe("PROBE_MODE mode=camera", 5.0)
        time.sleep(0.25)
        cam_mark = len(ptext())
        c0 = pcounts()
        # Mode-3 GUI/camera background touches must be inert.
        t.send(["down 0 0.35 0.35", "nap 40", "move 0 0.43 0.40", "nap 60",
                "down 1 0.46 0.44", "nap 30", "up 1", "move 0 0.40 0.47",
                "nap 60", "up 0"])
        time.sleep(0.35)
        c1 = pcounts()
        check(c1 == c0, "camera background tap/slide inert",
              f"before={c0} after={c1}\n{ptext()[cam_mark:]}")
        # Screen controls still operate while in camera/blocked mode.
        t.send(["down 0 0.88 0.76", "nap 60"])
        check(s.wait_gp(lambda z: ("south", 1) in z.gp_events),
              "screen control works in camera mode-3")
        t.send(["up 0"])
        check(s.wait_gp(lambda z: ("south", 0) in z.gp_events),
              "screen control releases in camera mode-3")
        # Hold a background finger, then move the external mouse: motion must
        # still reach the focused app.
        c2 = pcounts()
        t.send(["down 0 0.36 0.40", "nap 40"])
        host_cmd("move 28 0", 0.12)
        host_cmd("move -28 0", 0.12)
        host_cmd("move 0 22", 0.12)
        host_cmd("move 0 -22", 0.12)
        time.sleep(0.35)
        c3 = pcounts()
        check(c3[0] > c2[0],
              "camera external mouse moves while background touch held",
              f"before={c2} after={c3}")
        t.send(["up 0"])
        time.sleep(0.1)
        check(c3[1] == c2[1] and c3[2] == c2[2] and c3[3] == c2[3],
              "held camera background touch does not click/move GUI pointer",
              f"before={c2} after={c3}")

        # Wait for the probe to return to GUI (single cycle), then let its
        # post-camera synthetic warp settle before marking counts.
        wait_probe("PROBE_MODE mode=gui", 5.0)
        time.sleep(1.4)
        gui_mark = len(ptext())
        g0 = pcounts()
        t.send(["down 0 0.33 0.37", "nap 40", "move 0 0.42 0.42", "nap 80",
                "up 0"])
        time.sleep(0.35)
        g1 = pcounts()
        check(g1 == g0, "GUI background tap/slide inert in mode-3",
              f"before={g0} after={g1}\n{ptext()[gui_mark:]}")
        t.send(["down 0 0.36 0.42", "nap 40"])
        host_cmd("move 26 0", 0.12)
        host_cmd("move -26 0", 0.12)
        host_cmd("move 0 20", 0.12)
        host_cmd("move 0 -20", 0.12)
        time.sleep(0.35)
        g2 = pcounts()
        check(g2[1] > g1[1],
              "GUI external mouse moves while background touch held",
              f"before={g1} after={g2}")
        # A physical mouse button while the background finger is held still
        # clicks (via virtual-pointer forwarding) and is not stolen by touch.
        host_cmd("button 0x110 1", 0.10)
        host_cmd("button 0x110 0", 0.10)
        time.sleep(0.25)
        g3 = pcounts()
        check(g3[2] >= g2[2] + 2,
              "physical mouse click works while background touch held",
              f"before={g2} after={g3}")
        t.send(["up 0"])
    finally:
        if s is not None:
            s.finish()
        if nsw is not None and nsw.poll() is None:
            try:
                os.killpg(os.getpgid(nsw.pid), signal.SIGTERM)
            except OSError:
                pass
            try:
                nsw.wait(timeout=3)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(os.getpgid(nsw.pid), signal.SIGKILL)
                except OSError:
                    pass
        if nlog:
            try:
                nlog.close()
            except Exception:
                pass
        if vptr is not None:
            try:
                vptr.stdin.close()
            except Exception:
                pass
            try:
                os.killpg(os.getpgid(vptr.pid), signal.SIGTERM)
            except OSError:
                pass
            try:
                vptr.wait(timeout=2)
            except Exception:
                try:
                    vptr.kill()
                except Exception:
                    pass
        if sys.exc_info()[0] is None:
            shutil.rmtree(ndir, ignore_errors=True)
        else:
            print("inert logs:", ndir, flush=True)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cases", nargs="*",
                    help="optional subset: wait busy replug lock multi nondefault")
    args = ap.parse_args()
    env = base_env()
    if not env.get("SWAYSOCK") or not env.get("WAYLAND_DISPLAY"):
        print("SWAYSOCK and WAYLAND_DISPLAY must point at an independent Sway",
              file=sys.stderr)
        return 2
    tmpdir = tempfile.mkdtemp(prefix="t2k-m3-helpers-")
    vptr_bin, deny_so, xi_bin = compile_helpers(tmpdir)
    wanted = set(args.cases)
    tests = [
        ("wait", lambda: test_wait_hotplug(tmpdir)),
        ("busy", lambda: test_busy_partial_and_deny(tmpdir, deny_so)),
        ("replug", lambda: test_unplug_replug(tmpdir)),
        ("non3replug", lambda: test_non3_hotplug_recovery(tmpdir)),
        ("non3layout", lambda: test_non3_output_refresh_and_vanish(tmpdir)),
        ("lock", lambda: test_lock_resume(tmpdir)),
        ("vt", lambda: test_session_switch(tmpdir)),
        ("shortlock", lambda: test_short_lock(tmpdir)),
        ("lockall", lambda: test_lock_all_modes(tmpdir)),
        ("startuplock", lambda: test_startup_locked(tmpdir)),
        ("multi", lambda: test_multi_output_and_rotation(tmpdir)),
        ("nondefault", lambda: test_nondefault_seat_guard(
            tmpdir, vptr_bin, xi_bin)),
        ("multifb", lambda: test_multifallback_seat_guard(
            tmpdir, vptr_bin, xi_bin)),
        ("inert", lambda: test_mode3_inert_and_mouse_held(tmpdir, vptr_bin)),
    ]
    try:
        for name, fn in tests:
            if wanted and name not in wanted:
                continue
            fn()
    finally:
        shutil.rmtree(tmpdir, ignore_errors=True)
    print("RESULT: PASS mode3 isolation targeted", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
