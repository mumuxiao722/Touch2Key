#!/usr/bin/env python3
"""Automated live regression harness for touch2key nested-labwc sessions.

Runs synthetic touchscreen and external-mouse input against a Wayland probe
and an X11/XWayland probe inside real nested_labwc sessions:

  * mode 1 touchpad: screen/left+right, physical left+right, screen curve then
    physical curve continuity, relative motion, joystick concurrency orders
  * mode 2 touchscreen: screen clicks at different points, long-press right,
    physical clicks/curve after screen taps, touch-drag relative motion
  * mode 3 touchscreen_blocked: empty touches inert, controls and mouse live
  * every mode is repeated against an XWayland client to catch Wayland-only
    behaviour that breaks Steam-like X11 clients
  * pointer-constraint lock relative motion in mode 2

Requires an outer Wayland session, /dev/uinput, nested labwc, and built
touch2key test helpers (touch_inject, mouse_inject, hover_probe, and
hover_probe_x11 when X11 is available).
"""
import argparse
import json
import math
import os
import re
import select
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path

# Fixed hit targets for the scripted touches below.
DEFAULT_LAYOUT = "tests/input-targets.json"
GAMEPAD_NAME = "Microsoft X-Box 360 pad"
GAMEPAD_EVENT_FMT = "@llHHi"
GAMEPAD_EVENT_SIZE = struct.calcsize(GAMEPAD_EVENT_FMT)


def default_template_target(config_home):
    value = 14695981039346656037
    for byte in os.fsencode("default.json"):
        value = ((value ^ byte) * 1099511628211) & 0xffffffffffffffff
    path = Path(config_home) / "touch2key" / f"{value:016x}.json"
    path.parent.mkdir(parents=True, exist_ok=True)
    return path


def clamp(v, lo, hi):
    return lo if v < lo else hi if v > hi else v


def parse_events(lines):
    out = []
    for line in lines:
        m = re.match(r"EVENT t=([0-9.]+) ([A-Z0-9_]+)(.*)", line)
        if not m:
            continue
        kind = m.group(2)
        fields = {}
        for k, v in re.findall(r"([A-Za-z0-9_]+)=([^\s]+)", m.group(3)):
            fields[k] = v
        out.append({"kind": kind, "t": float(m.group(1)), "f": fields})
    return out


def motions(events):
    return [(float(e["f"]["x"]), float(e["f"]["y"]), int(e["f"].get("hover", "1")))
            for e in events if e["kind"] == "MOTION" and "x" in e["f"] and "y" in e["f"]]


def rels(events):
    return [(float(e["f"]["dx"]), float(e["f"]["dy"]))
            for e in events if e["kind"] == "REL" and "dx" in e["f"]]


def buttons(events, code=None, state=None):
    res = []
    for e in events:
        if e["kind"] != "BUTTON":
            continue
        b = int(e["f"].get("b", "0"), 16)
        st = e["f"].get("state", "")
        if code is not None and b != code:
            continue
        if state is not None and st != state:
            continue
        res.append((b, st, float(e["f"].get("x", "nan")),
                    float(e["f"].get("y", "nan"))))
    return res


def axes(events, axis=None):
    res = []
    for e in events:
        if e["kind"] != "AXIS":
            continue
        a = int(e["f"].get("axis", "0"))
        v = float(e["f"].get("value", "0"))
        if axis is not None and a != axis:
            continue
        res.append((a, v))
    return res


def parse_hover_states(lines):
    states = []
    for line in lines:
        m = re.match(r"EVENT t=[0-9.]+ HOVER ([01])", line)
        if m:
            states.append(int(m.group(1)))
    return states


def parse_event_lines_since(path, mark):
    lines = Path(path).read_text(errors="replace").splitlines()
    new_lines = lines[mark:]
    return new_lines, parse_events(new_lines), len(lines)


class RegressionFailure(Exception):
    pass


class Checker:
    def __init__(self):
        self.passed = 0
        self.failed = 0
        self.failures = []

    def check(self, cond, name, detail=""):
        if cond:
            self.passed += 1
            print(f"  PASS {name}")
        else:
            self.failed += 1
            msg = f"{name}" + (f" ({detail})" if detail else "")
            self.failures.append(msg)
            print(f"  FAIL {msg}")

    def eq(self, got, want, name, tol=0.0):
        if isinstance(got, (int, float)) and isinstance(want, (int, float)):
            ok = abs(got - want) <= tol
            self.check(ok, name, f"got {got}, want {want} +/- {tol}")
        else:
            self.check(got == want, name, f"got {got!r}, want {want!r}")


def decode_png_rgb(path):
    """Minimal PNG decoder for grim screenshots (8-bit RGB/RGBA/gray)."""
    data = Path(path).read_bytes()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a PNG file")
    pos = 8
    idat = bytearray()
    w = h = bd = ct = inter = None
    while pos + 8 <= len(data):
        ln = struct.unpack(">I", data[pos:pos + 4])[0]
        typ = data[pos + 4:pos + 8]
        chunk = data[pos + 8:pos + 8 + ln]
        pos += 12 + ln
        if typ == b"IHDR":
            w, h, bd, ct, _comp, _filt, inter = struct.unpack(">IIBBBBB", chunk)
        elif typ == b"IDAT":
            idat.extend(chunk)
        elif typ == b"IEND":
            break
    if not w or not h or bd != 8 or inter != 0 or ct not in (0, 2, 4, 6):
        raise ValueError(f"unsupported PNG format w={w} h={h} bd={bd} ct={ct} inter={inter}")
    bpp = {0: 1, 2: 3, 4: 2, 6: 4}[ct]
    stride = w * bpp
    raw = zlib.decompress(bytes(idat))
    if len(raw) < h * (stride + 1):
        raise ValueError("truncated PNG data")
    prev = bytearray(stride)
    rows = []
    p = 0
    for _y in range(h):
        ft = raw[p]
        p += 1
        line = bytearray(raw[p:p + stride])
        p += stride
        if ft == 1:
            for i in range(bpp, stride):
                line[i] = (line[i] + line[i - bpp]) & 255
        elif ft == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 255
        elif ft == 3:
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + ((a + prev[i]) >> 1)) & 255
        elif ft == 4:
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                pp = a + b - c
                pa = abs(pp - a)
                pb = abs(pp - b)
                pc = abs(pp - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                line[i] = (line[i] + pr) & 255
        elif ft != 0:
            raise ValueError(f"unknown PNG filter {ft}")
        prev = line
        if ct == 2:
            rows.append(bytes(line))
        elif ct == 6:
            rgb = bytearray(w * 3)
            for x in range(w):
                o = x * 4
                rgb[3 * x:3 * x + 3] = line[o:o + 3]
            rows.append(bytes(rgb))
        elif ct == 0:
            rgb = bytearray(w * 3)
            for x in range(w):
                v = line[x]
                rgb[3 * x] = v
                rgb[3 * x + 1] = v
                rgb[3 * x + 2] = v
            rows.append(bytes(rgb))
        else:
            rgb = bytearray(w * 3)
            for x in range(w):
                v = line[2 * x]
                rgb[3 * x] = v
                rgb[3 * x + 1] = v
                rgb[3 * x + 2] = v
            rows.append(bytes(rgb))
    return w, h, b"".join(rows)


class Session:
    def __init__(self, root, mode, backend, lock=False, verbose=False,
                 camera=False, camera_cycles=0, camera_ms=0, grab_gui=False,
                 compositor="nested", floating=False, flat=False):
        self.root = Path(root)
        self.mode = mode
        self.backend = backend
        self.lock = lock
        self.verbose = verbose
        self.camera = camera
        self.camera_cycles = camera_cycles
        self.camera_ms = camera_ms
        self.grab_gui = grab_gui
        self.compositor = compositor
        self.floating = floating
        self.flat = flat
        self.native = (compositor == "native")
        self.dir = Path(tempfile.mkdtemp(prefix=f"t2k-reg-{mode}-{backend}-"))
        self.config_home = self.dir / "config"
        self.event_log = self.dir / "probe.log"
        self.outer_log = self.dir / "outer.log"
        self.runtime_dir = Path(os.environ.get("XDG_RUNTIME_DIR",
                                               f"/run/user/{os.getuid()}"))
        self.pre_event_nodes = set(str(p) for p in Path("/sys/class/input").glob("event*"))
        self.proc = None
        self.touch = None
        self.mouse = None
        self.gp_fd = None
        self.gp_x = 0
        self.gp_y = 0
        self.gp_hist = []
        self.start()

    def base_env(self):
        env = os.environ.copy()
        rdir = str(self.runtime_dir)
        env.setdefault("XDG_RUNTIME_DIR", rdir)
        env.setdefault("WAYLAND_DISPLAY", "wayland-0")
        if "DBUS_SESSION_BUS_ADDRESS" not in env:
            env["DBUS_SESSION_BUS_ADDRESS"] = f"unix:path={rdir}/bus"
        for k in ("T2K_DEBUG_PTR", "T2K_NESTED_TOUCH_SOCKET",
                  "T2K_NESTED_CURSOR_SHM", "T2K_FOCUS_FILE"):
            env.pop(k, None)
        if not self.native:
            env.pop("DISPLAY", None)
            env.pop("SWAYSOCK", None)
        elif "DISPLAY" not in env and Path(rdir, "wayland-0").exists():
            env["DISPLAY"] = ":0"
        return env

    def config_target(self):
        return default_template_target(self.config_home)

    def make_config(self):
        data = json.loads((self.root / DEFAULT_LAYOUT).read_text())
        data["touch_mode"] = self.mode
        cfg = self.config_target()
        cfg.write_text(json.dumps(data, indent=2))
        self.cfg = cfg
        return cfg

    def start(self):
        cfg = self.make_config()
        self.cfg = cfg
        probe = self.root / ("hover_probe_x11" if self.backend == "x11" else "hover_probe")
        if not probe.exists():
            raise RegressionFailure(f"missing probe binary: {probe}")
        args = [str(probe), "--motion"]
        if self.lock:
            args.append("--lock")
        if self.camera:
            args.append("--camera-auto")
            if self.camera_ms > 0:
                args += ["--auto-camera-ms", str(self.camera_ms)]
        if self.camera_cycles > 1:
            args += ["--camera-cycles", str(self.camera_cycles),
                     "--auto-gui-ms", "2200", "--auto-camera-ms", "1000"]
        if self.grab_gui:
            args.append("--grab-gui")
        if self.floating:
            args.append("--floating")
        if self.flat:
            args.append("--flat")
        # The outer launch command runs inside the inner session shell. Keep
        # the probe alive and send its output to a dedicated event log.
        launch = " ".join(shlex_quote(a) for a in args)
        launch += f" > {shlex_quote(str(self.event_log))} 2>&1; echo PROBE_EXITED rc=$?; sleep 86400"
        env = self.base_env()
        env["XDG_CONFIG_HOME"] = str(self.config_home)
        # Create the synthetic mouse before the session and park the outer
        # pointer at the right edge, vertically centered. This deliberately
        # exercises the real-world case where the outer compositor clamps its
        # absolute cursor coordinate: the shim must use relative motion and
        # still move both axes. Doing this before launch does not move the new
        # session's initial logical cursor.
        self.start_mouse()
        if self.native:
            # Native Sway moves existing touch/pointer devices to its isolated
            # runtime seats before starting the session; create synthetic
            # devices first so they are picked up as well.
            self.start_touch()
            time.sleep(0.4)
        self.park_outer_pointer_edge()
        self.outer_fp = open(self.outer_log, "wb")
        backend_arg = "native_layer_shell" if self.native else "nested_labwc"
        cmd = [str(self.root / "touch2key"), "run", "--backend", backend_arg,
               "--launch", launch]
        if self.verbose:
            print("  launch:", cmd)
        self.proc = subprocess.Popen(cmd, cwd=str(self.root), env=env,
                                     stdout=self.outer_fp,
                                     stderr=subprocess.STDOUT,
                                     start_new_session=True)
        self.pid = self.proc.pid
        self.session_log = self.runtime_dir / f"touch2key-session-labwc-{self.pid}.log"
        deadline = time.time() + 20.0
        ready = False
        while time.time() < deadline:
            if self.proc.poll() is not None:
                break
            if self.event_log.exists():
                txt = self.event_log.read_text(errors="replace")
                if re.search(r"^READY ", txt, re.M):
                    ready = True
                    break
            time.sleep(0.05)
        if not ready:
            tail = ""
            for p in (self.outer_log, self.session_log, self.event_log):
                try:
                    tail += f"\n--- {p} ---\n" + p.read_text(errors="replace")[-2000:]
                except OSError:
                    pass
            self.cleanup()
            raise RegressionFailure(f"session did not become ready ({self.mode}/{self.backend}){tail}")
        if not self.native and os.environ.get("SWAYSOCK"):
            # Make the nested labwc toplevel fullscreen on the host Sway so
            # host touch/pointer coordinates map 1:1 to the whole output
            # instead of being offset by host titlebar/border decorations.
            try:
                env = os.environ.copy()
                env.setdefault("XDG_RUNTIME_DIR", str(self.runtime_dir))
                subprocess.run(
                    ["swaymsg", '[app_id="labwc"] fullscreen enable'],
                    env=env, stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL, timeout=3)
                time.sleep(0.20)
            except Exception:
                pass
        # Wait for the initial pointer enter to settle.
        time.sleep(0.25)
        self.ready_line = ""
        for line in self.event_log.read_text(errors="replace").splitlines():
            if line.startswith("READY "):
                self.ready_line = line
        self.start_touch()
        time.sleep(0.25)
        if not self.native:
            # Trigger host pointer focus/enter on the freshly mapped nested
            # compositor surface so subsequent host relative motion is
            # forwarded to the inner session.
            self.mouse.stdin.write("move 2 2\nnap 20\nmove -2 -2\n")
            self.mouse.stdin.flush()
            time.sleep(0.18)

    def park_outer_pointer_edge(self):
        # Push the host pointer into the right edge (and first toward the
        # bottom so we never trigger GNOME's top-left hot corner), then move
        # up to a vertically interior position. Horizontal motion at the edge
        # is where absolute host-coordinate forwarding loses one axis; the
        # shim's host relative-pointer path must keep both axes working.
        lines = []
        lines += ["move 80 0"] * 30          # right edge
        lines += ["nap 20"]
        lines += ["move 0 80"] * 30          # bottom edge
        lines += ["nap 20"]
        lines += ["move 0 -20"] * 30         # up toward vertical center
        if not self.native:
            # The nested compositor toplevel can be inset by its outer window
            # border/titlebar; step inward so the host pointer still targets
            # the nested surface and relative motion keeps being forwarded.
            lines += ["move -30 0", "nap 20"]
        self.mouse.stdin.write("\n".join(lines) + "\n")
        self.mouse.stdin.flush()
        time.sleep(0.45)
        if not self.native and os.environ.get("SWAYSOCK"):
            # Relative warps can overshoot on accelerated libinput; pin the
            # host pointer inside the nested window before it maps.
            try:
                env = os.environ.copy()
                env.setdefault("XDG_RUNTIME_DIR", str(self.runtime_dir))
                out = subprocess.check_output(
                    ["swaymsg", "-t", "get_outputs", "-r"],
                    env=env, text=True, timeout=3)
                o = json.loads(out)[0]["rect"]
                px = max(0, int(o["width"]) * 3 // 5)
                py = max(0, int(o["height"]) // 2)
                subprocess.run(
                    ["swaymsg", f"seat seat0 cursor set {px} {py}"],
                    env=env, stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL, timeout=3)
                time.sleep(0.08)
            except Exception:
                pass

    def start_touch(self):
        if self.touch:
            return
        self.touch = subprocess.Popen([str(self.root / "touch_inject")],
                                      stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                      stderr=subprocess.DEVNULL, text=True, bufsize=1,
                                      cwd=str(self.root))
        r, _, _ = select.select([self.touch.stdout], [], [], 5.0)
        if not r:
            raise RegressionFailure("touch_inject did not become ready")
        line = self.touch.stdout.readline().strip()
        if not line.startswith("INJECT_NODE "):
            raise RegressionFailure(f"touch_inject unexpected output: {line}")

    def start_mouse(self):
        if self.mouse:
            return
        self.mouse = subprocess.Popen([str(self.root / "mouse_inject")],
                                      stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                      stderr=subprocess.DEVNULL, text=True, bufsize=1,
                                      cwd=str(self.root))
        r, _, _ = select.select([self.mouse.stdout], [], [], 5.0)
        if not r:
            raise RegressionFailure("mouse_inject did not become ready")
        line = self.mouse.stdout.readline().strip()
        if not line.startswith("MOUSE_READY"):
            raise RegressionFailure(f"mouse_inject unexpected output: {line}")

    def mark(self):
        if not self.event_log.exists():
            return 0
        return len(self.event_log.read_text(errors="replace").splitlines())

    def send_touch(self, lines, extra_wait=0.18):
        dur = 0
        for line in lines:
            if line.startswith("nap "):
                dur += int(line.split()[1])
        self.touch.stdin.write("\n".join(lines) + "\n")
        self.touch.stdin.flush()
        time.sleep(dur / 1000.0 + extra_wait)

    def send_mouse(self, lines, extra_wait=0.18):
        dur = 0
        for line in lines:
            if line.startswith("nap "):
                dur += int(line.split()[1])
        self.mouse.stdin.write("\n".join(lines) + "\n")
        self.mouse.stdin.flush()
        time.sleep(dur / 1000.0 + extra_wait)

    def wait_since(self, mark, quiet=0.16, timeout=2.0):
        deadline = time.time() + timeout
        last_count = -1
        last_change = time.time()
        while time.time() < deadline:
            if self.event_log.exists():
                lines = self.event_log.read_text(errors="replace").splitlines()
                if len(lines) != last_count:
                    last_count = len(lines)
                    last_change = time.time()
            if time.time() - last_change >= quiet:
                break
            time.sleep(0.025)
        new_lines, evs, new_mark = parse_event_lines_since(self.event_log, mark)
        return new_lines, evs, new_mark

    def wait_until(self, pred, timeout=5.0, interval=0.05):
        deadline = time.time() + timeout
        lines = []
        while time.time() < deadline:
            lines = self.read_all_lines()
            if pred(lines):
                return lines
            time.sleep(interval)
        return self.read_all_lines()

    def inner_wayland_display(self):
        try:
            txt = self.outer_log.read_text(errors="replace")
        except OSError:
            txt = ""
        m = re.search(r"inner_display=(\S+)", txt)
        if m:
            return m.group(1)
        if self.native:
            return os.environ.get("WAYLAND_DISPLAY", "wayland-1")
        raise RegressionFailure("cannot determine inner Wayland display from outer log")

    def capture_screen(self, label="screen", include_cursor=False, scale=1):
        env = self.base_env()
        env["WAYLAND_DISPLAY"] = self.inner_wayland_display()
        out = self.dir / f"{label}.png"
        try:
            out.unlink()
        except OSError:
            pass
        cmd = ["grim"]
        if scale:
            cmd += ["-s", str(scale)]
        if include_cursor:
            cmd.append("-c")
        cmd.append(str(out))
        subprocess.run(cmd, env=env, stdout=subprocess.DEVNULL,
                       stderr=subprocess.PIPE, timeout=10, check=True)
        return decode_png_rgb(out)

    def capture_inner_region(self, x0, y0, w, h, label="probe_shot"):
        env = self.base_env()
        env["WAYLAND_DISPLAY"] = self.inner_wayland_display()
        out = self.dir / f"{label}.png"
        try:
            out.unlink()
        except OSError:
            pass
        geom = f"{int(x0)},{int(y0)} {int(w)}x{int(h)}"
        try:
            subprocess.run(["grim", "-g", geom, str(out)], env=env,
                           stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                           timeout=10, check=True)
            ww, hh, rgb = decode_png_rgb(out)
            return int(x0), int(y0), ww, hh, rgb
        except Exception as exc:
            # Older grim builds or unusual compositors: capture the whole
            # output and crop in Python as a fallback.
            full = self.dir / f"{label}_full.png"
            try:
                full.unlink()
            except OSError:
                pass
            try:
                subprocess.run(["grim", str(full)], env=env,
                               stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                               timeout=10, check=True)
                fw, fh, rgb = decode_png_rgb(full)
                cx0 = max(0, int(x0))
                cy0 = max(0, int(y0))
                cx1 = min(fw, cx0 + int(w))
                cy1 = min(fh, cy0 + int(h))
                crop = bytearray()
                for yy in range(cy0, cy1):
                    start = (yy * fw + cx0) * 3
                    crop.extend(rgb[start:start + (cx1 - cx0) * 3])
                return cx0, cy0, cx1 - cx0, cy1 - cy0, bytes(crop)
            except Exception as exc2:
                raise RegressionFailure(
                    f"grim capture failed ({exc}); fallback failed ({exc2})")

    def read_all_lines(self):
        if not self.event_log.exists():
            return []
        return self.event_log.read_text(errors="replace").splitlines()

    def current_pointer(self):
        lines = self.read_all_lines()
        evs = parse_events(lines)
        pos = None
        for e in evs:
            if e["kind"] in ("ENTER", "MOTION", "BUTTON") and "x" in e["f"]:
                pos = (float(e["f"]["x"]), float(e["f"]["y"]))
        return pos

    def read_cursor_shm(self):
        p = self.runtime_dir / f"touch2key-cursor-{self.pid}.shm"
        try:
            data = p.read_bytes()
        except OSError:
            return None
        if len(data) < 16:
            return None
        seq, valid, xq, yq = struct.unpack_from("<Iiii", data, 0)
        if not valid:
            return None
        return (xq / 256.0, yq / 256.0)

    def open_gamepad(self):
        if self.gp_fd is not None:
            return True
        deadline = time.time() + 3.0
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
                dev = Path("/dev/input") / ev.name
                try:
                    self.gp_fd = os.open(str(dev), os.O_RDONLY | os.O_NONBLOCK)
                    self.gp_x = 0
                    self.gp_y = 0
                    self.gp_hist.clear()
                    return True
                except OSError:
                    continue
            time.sleep(0.05)
        return False

    def drain_gamepad(self):
        if self.gp_fd is None:
            return
        while True:
            try:
                data = os.read(self.gp_fd, 4096)
            except (BlockingIOError, OSError):
                break
            if not data:
                break
            for off in range(0, len(data) - GAMEPAD_EVENT_SIZE + 1, GAMEPAD_EVENT_SIZE):
                _sec, _usec, typ, code, val = struct.unpack_from(GAMEPAD_EVENT_FMT, data, off)
                if typ == 3 and code == 0:  # EV_ABS ABS_X
                    self.gp_x = val
                    self.gp_hist.append(("x", val))
                elif typ == 3 and code == 1:  # EV_ABS ABS_Y
                    self.gp_y = val
                    self.gp_hist.append(("y", val))
                elif typ == 1 and code == 0x130:  # EV_KEY BTN_SOUTH
                    self.gp_hist.append(("south", val))

    def wait_gamepad(self, pred, timeout=1.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            self.drain_gamepad()
            if pred(self.gp_x, self.gp_y):
                return True
            time.sleep(0.02)
        self.drain_gamepad()
        return pred(self.gp_x, self.gp_y)

    def cleanup(self):
        for attr in ("touch", "mouse"):
            p = getattr(self, attr, None)
            if p and p.poll() is None:
                try:
                    if p.stdin:
                        p.stdin.close()
                except OSError:
                    pass
                try:
                    p.wait(timeout=1.5)
                except subprocess.TimeoutExpired:
                    p.kill()
                    try:
                        p.wait(timeout=1.0)
                    except subprocess.TimeoutExpired:
                        pass
            setattr(self, attr, None)
        if self.gp_fd is not None:
            try:
                os.close(self.gp_fd)
            except OSError:
                pass
            self.gp_fd = None
        if self.proc:
            try:
                if self.proc.poll() is None:
                    os.killpg(os.getpgid(self.proc.pid), signal.SIGTERM)
                    try:
                        self.proc.wait(timeout=3.0)
                    except subprocess.TimeoutExpired:
                        os.killpg(os.getpgid(self.proc.pid), signal.SIGKILL)
                        self.proc.wait(timeout=1.0)
            except (ProcessLookupError, PermissionError, OSError):
                pass
            self.proc = None
        try:
            self.outer_fp.close()
        except Exception:
            pass
        # Clean stale unowned shm files so back-to-back sessions do not fill /dev/shm.
        try:
            used = set()
            for maps in Path("/proc").glob("[0-9]*/maps"):
                try:
                    txt = maps.read_text(errors="ignore")
                except OSError:
                    continue
                for m in re.finditer(r"/dev/shm/(u1000-Shm_[0-9a-f]+)", txt):
                    used.add(m.group(1))
            for f in Path("/dev/shm").glob("u1000-Shm_*"):
                if f.name not in used:
                    try:
                        f.unlink()
                    except OSError:
                        pass
        except Exception:
            pass

    def tail_logs(self):
        out = []
        for p in (self.outer_log, self.session_log, self.event_log):
            try:
                out.append(f"--- {p} ---\n" + p.read_text(errors="replace")[-3000:])
            except OSError:
                pass
        return "\n".join(out)


def shlex_quote(s):
    return "'" + s.replace("'", "'\"'\"'") + "'"


def click_pair(chk, events, code, label, expect_x=None, expect_y=None, tol=25.0):
    downs = buttons(events, code=code, state="down")
    ups = buttons(events, code=code, state="up")
    chk.check(len(downs) >= 1 and len(ups) >= 1, f"{label} button 0x{code:x} down/up",
              f"downs={len(downs)} ups={len(ups)}")
    if expect_x is not None and downs:
        bx, by = downs[0][2], downs[0][3]
        ok = abs(bx - expect_x) <= tol and abs(by - expect_y) <= tol
        chk.check(ok, f"{label} click coordinates",
                  f"got ({bx:.1f},{by:.1f}) want ({expect_x:.1f},{expect_y:.1f}) +/-{tol}")
    return downs, ups


def check_middle_click_then_move(chk, sess, label):
    """Middle click followed by real external-mouse motion must stay live."""
    p0 = sess.current_pointer()
    mark = sess.mark()
    sess.send_mouse(["nap 15", "click middle 55", "nap 20",
                     "move -18 8", "nap 25", "move 6 0"],
                    extra_wait=0.30)
    lines, ev, mark = sess.wait_since(mark)
    click_pair(chk, ev, 0x112, f"{label} physical mouse middle click")
    ms = motions(ev)
    max_move = 0.0
    if p0 is not None:
        for x, y, _h in ms:
            max_move = max(max_move, math.hypot(x - p0[0], y - p0[1]))
    else:
        max_move = 1.0 if ms else 0.0
    p1 = sess.current_pointer()
    final_move = 0.0
    if p0 is not None and p1 is not None:
        final_move = math.hypot(p1[0] - p0[0], p1[1] - p0[1])
    chk.check(len(ms) >= 1 and max(max_move, final_move) >= 5.0,
              f"{label} mouse moves after middle click",
              f"motions={len(ms)} max_move={max_move:.1f} final={final_move:.1f} p0={p0} p1={p1}")
    return lines, ev


def check_no_hover_flicker(chk, lines, label):
    states = parse_hover_states(lines)
    chk.check(0 not in states, f"{label}: no hover-off flicker",
              f"hover states={states[:10]}")


def check_trajectory(chk, events, label, start=None, expected_end=None,
                     min_dx=30.0, max_step=140.0, curve_amp=10.0,
                     end_tol=25.0, start_tol=45.0):
    ms = motions(events)
    chk.check(len(ms) >= 4, f"{label}: motion samples", f"got {len(ms)}")
    if len(ms) < 2:
        return ms
    ok_hover = all(m[2] == 1 for m in ms)
    chk.check(ok_hover, f"{label}: all motion hover=1",
              f"hover values={[m[2] for m in ms[:10]]}")
    if start is not None:
        dist0 = math.hypot(ms[0][0] - start[0], ms[0][1] - start[1])
        chk.check(dist0 <= start_tol, f"{label}: starts near previous cursor",
                  f"first=({ms[0][0]:.1f},{ms[0][1]:.1f}) prev=({start[0]:.1f},{start[1]:.1f}) d={dist0:.1f}")
    dx = ms[-1][0] - ms[0][0]
    chk.check(dx >= min_dx, f"{label}: net x movement", f"dx={dx:.1f} want>={min_dx}")
    backward = 0
    for i in range(1, len(ms)):
        if ms[i][0] < ms[i - 1][0] - 3.0:
            backward += 1
    chk.check(backward == 0, f"{label}: x monotonic", f"backward steps={backward}")
    mx = 0.0
    for i in range(1, len(ms)):
        step = math.hypot(ms[i][0] - ms[i - 1][0], ms[i][1] - ms[i - 1][1])
        mx = max(mx, step)
    chk.check(mx <= max_step, f"{label}: no sudden jump", f"max step={mx:.1f} limit={max_step}")
    ys = [m[1] for m in ms]
    xs = [m[0] for m in ms]
    if xs[-1] - xs[0] > 1.0:
        span_x = xs[-1] - xs[0]
        max_dev = 0.0
        for x, y in zip(xs, ys):
            frac = (x - xs[0]) / span_x
            expected = ys[0] + frac * (ys[-1] - ys[0])
            max_dev = max(max_dev, abs(y - expected))
        chk.check(max_dev >= curve_amp, f"{label}: curved trajectory deviation",
                  f"max deviation from chord={max_dev:.1f} amp>={curve_amp}")
    else:
        chk.check(max(ys) - ys[0] >= curve_amp, f"{label}: curved y rise",
                  f"rise={max(ys) - ys[0]:.1f} amp>={curve_amp}")
    if expected_end is not None:
        d = math.hypot(ms[-1][0] - expected_end[0], ms[-1][1] - expected_end[1])
        chk.check(d <= end_tol, f"{label}: final position",
                  f"got=({ms[-1][0]:.1f},{ms[-1][1]:.1f}) want=({expected_end[0]:.1f},{expected_end[1]:.1f}) d={d:.1f}")
    return ms


def make_touch_curve(slot, start, end, amp, steps=20, hold_ms=12, release=True):
    lines = [f"down {slot} {start[0]:.6f} {start[1]:.6f}"]
    for i in range(1, steps + 1):
        t = i / steps
        x = start[0] + (end[0] - start[0]) * t
        y = start[1] + (end[1] - start[1]) * t + amp * math.sin(math.pi * t)
        lines.append(f"move {slot} {x:.6f} {y:.6f}")
        lines.append(f"nap {hold_ms}")
    if release:
        lines.append(f"nap 30")
        lines.append(f"up {slot}")
    return lines


def make_mouse_curve(steps=20, dx=2, dy_mag=2, nap_ms=13):
    lines = []
    for i in range(steps):
        if i < 8:
            dy = dy_mag
        elif i < 12:
            dy = 0
        else:
            dy = -dy_mag
        lines.append(f"move {dx} {dy}")
        lines.append(f"nap {nap_ms}")
    return lines


def make_touch_circle(slot, cx, cy, rx, ry, steps=24, hold_ms=12,
                      release=True):
    """Normalized touch circle starting at angle 0 (rightmost point)."""
    lines = [f"down {slot} {cx + rx:.6f} {cy:.6f}"]
    for i in range(1, steps + 1):
        a = 2.0 * math.pi * i / steps
        x = cx + rx * math.cos(a)
        y = cy + ry * math.sin(a)
        lines.append(f"move {slot} {x:.6f} {y:.6f}")
        lines.append(f"nap {hold_ms}")
    if release:
        lines.append("nap 30")
        lines.append(f"up {slot}")
    return lines


def make_mouse_circle(radius=45, steps=24, nap_ms=30):
    """Integer relative mouse deltas that form a closed circle."""
    pts = []
    for i in range(steps + 1):
        a = 2.0 * math.pi * i / steps
        pts.append((int(round(radius * math.cos(a))),
                    int(round(radius * math.sin(a)))))
    # Guarantee exact closure despite independent coordinate rounding.
    pts[-1] = pts[0]
    lines = []
    for i in range(1, len(pts)):
        dx = pts[i][0] - pts[i - 1][0]
        dy = pts[i][1] - pts[i - 1][1]
        lines.append(f"move {dx} {dy}")
        lines.append(f"nap {nap_ms}")
    return lines


def check_circle_trajectory(chk, events, label, center=None, start=None,
                            min_x_span=60.0, min_y_span=60.0,
                            min_radius=30.0, max_step=90.0,
                            start_tol=45.0, close_tol=55.0,
                            min_sweep=4.5):
    ms = motions(events)
    chk.check(len(ms) >= 8, f"{label}: motion samples", f"got {len(ms)}")
    if len(ms) < 4:
        return ms
    chk.check(all(m[2] == 1 for m in ms), f"{label}: all motion hover=1",
              f"hover values={[m[2] for m in ms[:10]]}")
    if start is not None:
        d0 = math.hypot(ms[0][0] - start[0], ms[0][1] - start[1])
        chk.check(d0 <= start_tol, f"{label}: starts near expected point",
                  f"first=({ms[0][0]:.1f},{ms[0][1]:.1f}) expected=({start[0]:.1f},{start[1]:.1f}) d={d0:.1f}")
    xs = [m[0] for m in ms]
    ys = [m[1] for m in ms]
    x_span = max(xs) - min(xs)
    y_span = max(ys) - min(ys)
    chk.check(x_span >= min_x_span and y_span >= min_y_span,
              f"{label}: full two-axis circle",
              f"x span={x_span:.1f} y span={y_span:.1f} min=({min_x_span},{min_y_span})")
    mx = 0.0
    for i in range(1, len(ms)):
        step = math.hypot(ms[i][0] - ms[i - 1][0], ms[i][1] - ms[i - 1][1])
        mx = max(mx, step)
    chk.check(mx <= max_step, f"{label}: no sudden jump",
              f"max step={mx:.1f} limit={max_step}")
    geom_center = ((min(xs) + max(xs)) * 0.5,
                   (min(ys) + max(ys)) * 0.5)
    if center is None:
        center = geom_center
    radii = [math.hypot(x - center[0], y - center[1]) for x, y in zip(xs, ys)]
    chk.check(max(radii) >= min_radius, f"{label}: circular radius",
              f"max radius={max(radii):.1f} min={min_radius}")
    # Total angular sweep around the bounding-box center: catches
    # back-and-forth or vertical-only movement. Outer pointer acceleration can
    # slightly shift a physical mouse circle, so use the measured geometry
    # center here rather than the exact pre-circle cursor coordinate.
    sweep = 0.0
    prev_ang = None
    for x, y in zip(xs, ys):
        ang = math.atan2(y - geom_center[1], x - geom_center[0])
        if prev_ang is not None:
            diff = ang - prev_ang
            while diff > math.pi:
                diff -= 2.0 * math.pi
            while diff < -math.pi:
                diff += 2.0 * math.pi
            sweep += diff
        prev_ang = ang
    chk.check(abs(sweep) >= min_sweep, f"{label}: completes circular sweep",
              f"sweep={sweep:.2f} rad min={min_sweep}")
    dclose = math.hypot(xs[-1] - xs[0], ys[-1] - ys[0])
    chk.check(dclose <= close_tol, f"{label}: closes the loop",
              f"first=({xs[0]:.1f},{ys[0]:.1f}) last=({xs[-1]:.1f},{ys[-1]:.1f}) d={dclose:.1f}")
    return ms


def check_relative(chk, events, label, min_count=3, min_sum_dx=20.0):
    r = rels(events)
    chk.check(len(r) >= min_count, f"{label}: relative events",
              f"count={len(r)} want>={min_count}")
    if not r:
        return
    sumdx = sum(x for x, _ in r)
    sumdy = sum(y for _, y in r)
    chk.check(sumdx >= min_sum_dx, f"{label}: relative dx direction",
              f"sumdx={sumdx:.2f} want>={min_sum_dx}")
    chk.check(any(y > 0.2 for _, y in r) and any(y < -0.2 for _, y in r),
              f"{label}: relative curve dy signs",
              f"sumdy={sumdy:.2f}")


def check_relative_no_spike(chk, events, label, max_abs=100.0,
                            min_count=3, expect_sum=None, sum_tol=80.0):
    """Relative motion sanity check for touch-drag transitions.

    Two swipes may start/end at very different screen points. The absolute
    pointer warp at touch-down is fine, but the relative-pointer stream fed to
    pointer-locked games must not contain the large jump between the previous
    landing point and the new touch-down point, otherwise the game camera
    snaps for one frame.
    """
    r = rels(events)
    chk.check(len(r) >= min_count, f"{label}: relative events",
              f"count={len(r)} want>={min_count}")
    if not r:
        return
    max_mag = 0.0
    max_dx = 0.0
    max_dy = 0.0
    for dx, dy in r:
        max_dx = max(max_dx, abs(dx))
        max_dy = max(max_dy, abs(dy))
        max_mag = max(max_mag, math.hypot(dx, dy))
    chk.check(max_mag <= max_abs, f"{label}: no sudden relative spike",
              f"max step={max_mag:.2f} maxdx={max_dx:.2f} maxdy={max_dy:.2f} limit={max_abs}")
    sumdx = sum(x for x, _ in r)
    sumdy = sum(y for _, y in r)
    if expect_sum is not None:
        ex, ey = expect_sum
        chk.check(abs(sumdx - ex) <= sum_tol, f"{label}: relative dx matches drag",
                  f"sumdx={sumdx:.2f} expected={ex:.2f} tol={sum_tol}")
        chk.check(abs(sumdy - ey) <= sum_tol, f"{label}: relative dy matches drag",
                  f"sumdy={sumdy:.2f} expected={ey:.2f} tol={sum_tol}")


def test_mode1(chk, sess):
    is_way = sess.backend == "wayland"
    W, H = sess.width, sess.height
    p0 = sess.current_pointer()
    chk.check(p0 is not None, "mode1 initial pointer position")

    # Screen touchpad left tap.
    mark = sess.mark()
    sess.send_touch(["down 0 0.50 0.44", "nap 40", "up 0"])
    lines, ev, mark = sess.wait_since(mark)
    click_pair(chk, ev, 0x110, "mode1 screen left tap")
    check_no_hover_flicker(chk, lines, "mode1 screen left tap")
    # Screen two-finger right tap.
    mark = sess.mark()
    sess.send_touch(["down 0 0.50 0.44", "down 1 0.515 0.445",
                     "nap 30", "up 0", "up 1"], extra_wait=0.25)
    lines, ev, mark = sess.wait_since(mark)
    click_pair(chk, ev, 0x111, "mode1 screen right two-finger tap")
    check_no_hover_flicker(chk, lines, "mode1 screen right tap")
    # Physical left/right clicks. Send one small physical motion first so the
    # outer compositor has established host pointer focus on the nested window
    # before the first button event.
    for code, name in ((0x110, "left"), (0x111, "right")):
        mark = sess.mark()
        pre = ["move -2 0", "nap 25"] if name == "left" else []
        sess.send_mouse(pre + ["nap 20", f"click {name} 55"], extra_wait=0.22)
        lines, ev, mark = sess.wait_since(mark)
        click_pair(chk, ev, code, f"mode1 physical mouse {name} click")
        check_no_hover_flicker(chk, lines, f"mode1 physical {name} click")
    check_middle_click_then_move(chk, sess, "mode1")

    # Screen touchpad circular move (full two-axis closed loop).
    p_start = sess.current_pointer()
    mark = sess.mark()
    circle_cx, circle_cy = 0.50, 0.45
    circle_rx, circle_ry = 0.035, 0.052
    sess.send_touch(make_touch_circle(0, circle_cx, circle_cy,
                                      circle_rx, circle_ry, steps=24),
                    extra_wait=0.25)
    lines, ev, mark = sess.wait_since(mark)
    geo = W / 3048.0 if sess.native else 1.0
    geo_y = H / 2032.0 if sess.native else 1.0
    check_circle_trajectory(chk, ev, "mode1 screen touchpad circle",
                            center=p_start, start=p_start,
                            min_x_span=140.0 * geo,
                            min_y_span=140.0 * geo_y,
                            min_radius=55.0 * geo, max_step=75.0,
                            start_tol=65.0, close_tol=55.0)
    check_no_hover_flicker(chk, lines, "mode1 screen circle")
    if is_way:
        check_relative_no_spike(chk, ev, "mode1 screen circle relative",
                                max_abs=100.0, min_count=6,
                                expect_sum=(0.0, 0.0), sum_tol=80.0)
    p_after_screen = sess.current_pointer()

    # Physical mouse circle continues from the screen cursor position. The
    # outer host pointer is parked at the right screen edge by the harness, so
    # this also verifies that horizontal motion is not lost at the edge.
    mark = sess.mark()
    sess.send_mouse(make_mouse_circle(radius=45, steps=24), extra_wait=0.25)
    lines, ev, mark = sess.wait_since(mark)
    check_circle_trajectory(chk, ev, "mode1 physical mouse circle",
                            center=None, start=p_after_screen,
                            min_x_span=90.0, min_y_span=90.0,
                            min_radius=45.0, max_step=85.0,
                            start_tol=55.0, close_tol=65.0)
    check_no_hover_flicker(chk, lines, "mode1 physical circle")
    if is_way:
        check_relative_no_spike(chk, ev, "mode1 physical circle relative",
                                max_abs=100.0, min_count=6,
                                expect_sum=(0.0, 0.0), sum_tol=90.0)
    p_after_circle = sess.current_pointer()
    if not sess.native:
        shm = sess.read_cursor_shm()
        chk.check(shm is not None, "mode1 cursor shm readable")
        if shm and p_after_circle:
            d = math.hypot(shm[0] - p_after_circle[0], shm[1] - p_after_circle[1])
            chk.check(d <= 8.0, "mode1 software cursor follows physical mouse",
                      f"shm=({shm[0]:.1f},{shm[1]:.1f}) pointer=({p_after_circle[0]:.1f},{p_after_circle[1]:.1f}) d={d:.1f}")

    # Violent fast shaking: the overlay software cursor and the real inner
    # seat pointer must stay locked together without losing fast relative
    # deltas (which previously produced two visibly separated cursors).
    p_shake0 = sess.current_pointer()
    mark = sess.mark()
    shake = []
    for _ in range(14):
        shake += ["move 18 9", "nap 1", "move -18 -9", "nap 1"]
    shake += ["nap 80"]
    sess.send_mouse(shake, extra_wait=0.22)
    lines, ev, mark = sess.wait_since(mark)
    p_shake1 = sess.current_pointer()
    if not sess.native:
        shm = sess.read_cursor_shm()
        if shm and p_shake1:
            d = math.hypot(shm[0] - p_shake1[0], shm[1] - p_shake1[1])
            chk.check(d <= 4.0, "mode1 fast shake cursor stays synchronized",
                      f"shm=({shm[0]:.1f},{shm[1]:.1f}) pointer=({p_shake1[0]:.1f},{p_shake1[1]:.1f}) d={d:.1f}")
    if p_shake1 and p_shake0:
        drift = math.hypot(p_shake1[0] - p_shake0[0], p_shake1[1] - p_shake0[1])
        chk.check(drift <= 120.0, "mode1 fast shake does not fling cursor",
                  f"drift={drift:.1f} from {p_shake0} to {p_shake1}")
    check_no_hover_flicker(chk, lines, "mode1 fast shake")
    if is_way:
        r = rels(ev)
        max_rel = max((math.hypot(x, y) for x, y in r), default=0.0)
        chk.check(len(r) >= 4 and max_rel <= 260.0,
                  "mode1 fast shake relative deltas bounded",
                  f"count={len(r)} max={max_rel:.1f}")

    # Two-finger vertical slide must emit wheel scroll in both directions and
    # must not jump the pointer/camera when the two fingers land apart.
    def two_finger_vertical(y0, y1, steps=10):
        script = ["down 0 0.45 0.44", "nap 25",
                  "down 1 0.55 0.47", "nap 25"]
        for i in range(1, steps + 1):
            t = i / float(steps)
            y = 0.44 + (y1 - y0) * t
            script += [f"move 0 0.45 {y:.6f}", "nap 12",
                       f"move 1 0.55 {y + 0.03:.6f}", "nap 12"]
        script += ["up 1", "nap 20", "up 0", "nap 80"]
        return script
    p_scroll0 = sess.current_pointer()
    mark = sess.mark()
    sess.send_touch(two_finger_vertical(0.44, 0.36), extra_wait=0.25)
    lines, ev, mark = sess.wait_since(mark)
    ax_up = axes(ev, 0)
    up_sum = sum(v for _, v in ax_up)
    chk.check(len(ax_up) >= 1 and abs(up_sum) > 0.1,
              "mode1 two-finger slide up scrolls wheel",
              f"axis_events={ax_up[:10]} sum={up_sum:.2f}")
    p_scroll1 = sess.current_pointer()
    moved_scroll = 0.0
    if p_scroll0 and p_scroll1:
        moved_scroll = math.hypot(p_scroll1[0] - p_scroll0[0],
                                  p_scroll1[1] - p_scroll0[1])
    max_motion = 0.0
    if p_scroll0:
        for mx, my, _h in motions(ev):
            max_motion = max(max_motion, math.hypot(mx - p_scroll0[0],
                                                    my - p_scroll0[1]))
    chk.check(moved_scroll <= 1.0 and max_motion <= 1.0,
              "mode1 two-finger scroll does not move pointer",
              f"motions={len(motions(ev))} moved={moved_scroll:.1f} max={max_motion:.1f} {p_scroll0}->{p_scroll1}")
    mark = sess.mark()
    sess.send_touch(two_finger_vertical(0.44, 0.52), extra_wait=0.25)
    lines, ev, mark = sess.wait_since(mark)
    ax_down = axes(ev, 0)
    down_sum = sum(v for _, v in ax_down)
    chk.check(len(ax_down) >= 1 and abs(down_sum) > 0.1,
              "mode1 two-finger slide down scrolls wheel",
              f"axis_events={ax_down[:10]} sum={down_sum:.2f}")
    chk.check(up_sum * down_sum < 0.0,
              "mode1 two-finger scroll directions are opposite",
              f"up_sum={up_sum:.2f} down_sum={down_sum:.2f}")

    # Single-finger hold followed by sliding must keep moving the pointer
    # without a synthetic left-button drag: mode 1 hold-drag was removed
    # because it conflicted with normal touchpad cursor sliding.
    mark = sess.mark()
    lx0, ly0 = 0.45, 0.42
    script = [f"down 0 {lx0:.6f} {ly0:.6f}", "nap 1150"]
    for i in range(1, 7):
        script += [f"move 0 {lx0 + 0.015 * i:.6f} {ly0:.6f}", "nap 14"]
    script += ["up 0"]
    sess.send_touch(script, extra_wait=0.30)
    lines, ev, mark = sess.wait_since(mark)
    ldown = buttons(ev, code=0x110, state="down")
    rdown = buttons(ev, code=0x111, state="down")
    chk.check(len(ldown) == 0,
              "mode1 long-press slide does not hold left button",
              f"left_down={len(ldown)}")
    chk.check(len(rdown) == 0,
              "mode1 long-press slide does not right click",
              f"right_down={len(rdown)}")
    chk.check(len(motions(ev)) >= 2,
              "mode1 long-press slide moves pointer",
              f"motions={len(motions(ev))}")

    # Move the physical mouse away from the last touchpad cursor, then tap the
    # touchpad. The click must happen at the current (physical-mouse) cursor
    # position without flashing back to the previous touchpad position.
    mark = sess.mark()
    sess.send_mouse(["move 18 8", "nap 25", "move 6 0"], extra_wait=0.25)
    lines, ev, mark = sess.wait_since(mark)
    p_phys = sess.current_pointer()
    moved = math.hypot(p_phys[0] - p_after_circle[0], p_phys[1] - p_after_circle[1])
    chk.check(moved >= (15.0 if sess.native else 25.0),
              "mode1 physical move before touchpad tap",
              f"moved={moved:.1f} from {p_after_circle} to {p_phys}")
    mark = sess.mark()
    sess.send_touch(["down 0 0.50 0.44", "nap 40", "up 0"], extra_wait=0.22)
    lines, ev, mark = sess.wait_since(mark)
    click_pair(chk, ev, 0x110, "mode1 touchpad tap after physical move",
               expect_x=p_phys[0], expect_y=p_phys[1], tol=15.0)
    tap_ms = motions(ev)
    chk.check(len(tap_ms) == 0 or
              all(math.hypot(x - p_phys[0], y - p_phys[1]) <= 3.0 for x, y, _ in tap_ms),
              "mode1 touchpad tap does not snap cursor back",
              f"motions={tap_ms[:4]} current={p_phys}")
    check_no_hover_flicker(chk, lines, "mode1 tap after physical move")
    if not sess.native:
        shm = sess.read_cursor_shm()
        if shm and p_phys:
            d = math.hypot(shm[0] - p_phys[0], shm[1] - p_phys[1])
            chk.check(d <= 8.0, "mode1 cursor shm stays at physical position after tap",
                      f"shm=({shm[0]:.1f},{shm[1]:.1f}) pointer=({p_phys[0]:.1f},{p_phys[1]:.1f}) d={d:.1f}")


def test_mode2(chk, sess):
    is_way = sess.backend == "wayland"
    W, H = sess.width, sess.height
    # Screen taps at several distinct points.
    targets = [(0.32, 0.42), (0.50, 0.50), (0.68, 0.44)]
    for idx, (nx, ny) in enumerate(targets):
        mark = sess.mark()
        sess.send_touch([f"down 0 {nx:.6f} {ny:.6f}", "nap 35", "up 0"])
        lines, ev, mark = sess.wait_since(mark)
        ex, ey = nx * W, ny * H
        click_pair(chk, ev, 0x110, f"mode2 screen tap {idx}", expect_x=ex, expect_y=ey, tol=20.0)
        check_no_hover_flicker(chk, lines, f"mode2 screen tap {idx}")
        ms = motions(ev)
        chk.check(len(ms) >= 1 and math.hypot(ms[-1][0] - ex, ms[-1][1] - ey) <= 20.0,
                  f"mode2 screen tap {idx} moves to tap point",
                  f"last={ms[-1] if ms else None} want=({ex:.1f},{ey:.1f})")
    # Long-press right click at another point.
    nx, ny = 0.58, 0.46
    mark = sess.mark()
    sess.send_touch([f"down 0 {nx:.6f} {ny:.6f}", "nap 680", "up 0"], extra_wait=0.25)
    lines, ev, mark = sess.wait_since(mark)
    click_pair(chk, ev, 0x111, "mode2 screen long-press right", expect_x=nx * W, expect_y=ny * H, tol=20.0)
    check_no_hover_flicker(chk, lines, "mode2 long-press")
    # Long-press followed by a slide is a left-button drag in GUI mode.
    lx0, ly0 = 0.40, 0.44
    script = [f"down 0 {lx0:.6f} {ly0:.6f}", "nap 680"]
    for i in range(1, 7):
        script += [f"move 0 {lx0 + 0.02 * i:.6f} {ly0:.6f}", "nap 14"]
    script += ["up 0"]
    mark = sess.mark()
    sess.send_touch(script, extra_wait=0.25)
    lines, ev, mark = sess.wait_since(mark)
    ldown = buttons(ev, code=0x110, state="down")
    lup = buttons(ev, code=0x110, state="up")
    rdown = buttons(ev, code=0x111, state="down")
    chk.check(len(ldown) >= 1 and len(lup) >= 1,
              "mode2 long-press slide left drag down/up",
              f"left_down={len(ldown)} left_up={len(lup)}")
    chk.check(len(rdown) == 0,
              "mode2 long-press slide does not right click",
              f"right_down={len(rdown)}")
    chk.check(len(motions(ev)) >= 2,
              "mode2 long-press slide moves pointer",
              f"motions={len(motions(ev))}")
    if sess.native and sess.backend == "x11":
        check_no_hover_flicker(chk, lines, "mode2 drag release")
        if lup:
            chk.check(math.hypot(lup[-1][2] - (lx0 + 0.12) * W,
                                 lup[-1][3] - ly0 * H) <= 8,
                      "mode2 drag releases at finger endpoint", str(lup[-1]))
    # Physical clicks at current cursor.
    for code, name in ((0x110, "left"), (0x111, "right")):
        mark = sess.mark()
        pre = ["move -2 0", "nap 25"] if name == "left" else []
        sess.send_mouse(pre + ["nap 20", f"click {name} 55"], extra_wait=0.22)
        lines, ev, mark = sess.wait_since(mark)
        downs, _ = click_pair(chk, ev, code, f"mode2 physical mouse {name} click")
        if sess.native and sess.backend == "x11" and downs and lup:
            chk.check(math.hypot(downs[0][2] - lup[-1][2],
                                 downs[0][3] - lup[-1][3]) <= 12,
                      f"mode2 mouse {name} stays near drag release", str(downs[0]))
        check_no_hover_flicker(chk, lines, f"mode2 physical {name}")
    check_middle_click_then_move(chk, sess, "mode2")
    # Two-finger vertical slide scrolls the wheel in mode 2 as well.
    def two_finger_vertical2(x0, y0, y1, steps=10):
        script = [f"down 0 {x0:.4f} {y0:.4f}", "nap 25",
                  f"down 1 {x0 + 0.10:.4f} {y0 + 0.03:.4f}", "nap 25"]
        for i in range(1, steps + 1):
            t = i / float(steps)
            y = y0 + (y1 - y0) * t
            script += [f"move 0 {x0:.4f} {y:.6f}", "nap 12",
                       f"move 1 {x0 + 0.10:.4f} {y + 0.03:.6f}", "nap 12"]
        script += ["up 1", "nap 20", "up 0", "nap 80"]
        return script
    mark = sess.mark()
    sess.send_touch(two_finger_vertical2(0.45, 0.44, 0.36), extra_wait=0.25)
    lines, ev, mark = sess.wait_since(mark)
    ax_up = axes(ev, 0)
    up_sum = sum(v for _, v in ax_up)
    chk.check(len(ax_up) >= 1 and abs(up_sum) > 0.1,
              "mode2 two-finger slide up scrolls wheel",
              f"axis_events={ax_up[:10]} sum={up_sum:.2f}")
    mark = sess.mark()
    # Start the second gesture away from the first touch point/hole.
    sess.send_touch(two_finger_vertical2(0.55, 0.44, 0.52), extra_wait=0.25)
    lines, ev, mark = sess.wait_since(mark)
    ax_down = axes(ev, 0)
    down_sum = sum(v for _, v in ax_down)
    chk.check(len(ax_down) >= 1 and abs(down_sum) > 0.1,
              "mode2 two-finger slide down scrolls wheel",
              f"axis_events={ax_down[:10]} sum={down_sum:.2f}")
    chk.check(up_sum * down_sum < 0.0,
              "mode2 two-finger scroll directions are opposite",
              f"up_sum={up_sum:.2f} down_sum={down_sum:.2f}")
    # Touch circle first, then physical-mouse circle from the landing point.
    circle_cx, circle_cy = 0.50, 0.45
    circle_rx, circle_ry = 0.035, 0.052
    circle_center = (circle_cx * W, circle_cy * H)
    circle_start = ((circle_cx + circle_rx) * W, circle_cy * H)
    mark = sess.mark()
    sess.send_touch(make_touch_circle(0, circle_cx, circle_cy,
                                      circle_rx, circle_ry, steps=24),
                    extra_wait=0.25)
    lines, ev, mark = sess.wait_since(mark)
    exp_span_x = 2.0 * circle_rx * W
    exp_span_y = 2.0 * circle_ry * H
    check_circle_trajectory(chk, ev, "mode2 screen touch circle",
                            center=circle_center, start=circle_start,
                            min_x_span=max(60.0, 0.8 * exp_span_x),
                            min_y_span=max(60.0, 0.8 * exp_span_y),
                            min_radius=max(35.0, 0.72 * min(circle_rx * W,
                                                         circle_ry * H)),
                            max_step=85.0,
                            start_tol=30.0, close_tol=65.0)
    check_no_hover_flicker(chk, lines, "mode2 screen touch circle")
    if is_way:
        check_relative_no_spike(chk, ev, "mode2 screen touch circle relative",
                                max_abs=100.0, min_count=6,
                                expect_sum=(0.0, 0.0), sum_tol=85.0)
    p_after_touch = sess.current_pointer()

    mark = sess.mark()
    sess.send_mouse(make_mouse_circle(radius=45, steps=24), extra_wait=0.25)
    lines, ev, mark = sess.wait_since(mark)
    check_circle_trajectory(chk, ev, "mode2 physical mouse circle",
                            center=None, start=p_after_touch,
                            min_x_span=90.0, min_y_span=90.0,
                            min_radius=45.0, max_step=85.0,
                            start_tol=55.0, close_tol=65.0)
    check_no_hover_flicker(chk, lines, "mode2 physical circle")
    if is_way:
        check_relative_no_spike(chk, ev, "mode2 physical circle relative",
                                max_abs=100.0, min_count=6,
                                expect_sum=(0.0, 0.0), sum_tol=90.0)
    p_final = sess.current_pointer()
    shm = sess.read_cursor_shm()
    if shm and p_final:
        d = math.hypot(shm[0] - p_final[0], shm[1] - p_final[1])
        chk.check(d <= 8.0, "mode2 software cursor follows physical mouse",
                  f"shm={shm[:2]} pointer={p_final} d={d:.1f}")

    # Two consecutive touch swipes with very different landing points. The
    # absolute pointer warp at each new touch-down is expected, but relative
    # motion must stay smooth (no one-frame jump equal to the distance between
    # the previous release point and the next touch-down point).
    drag_cases = [
        ((0.34, 0.42), (0.46, 0.50), 0.030),
        ((0.62, 0.45), (0.74, 0.53), 0.035),
    ]
    for idx, (start_n, end_n, amp) in enumerate(drag_cases, 1):
        mark = sess.mark()
        sess.send_touch(make_touch_curve(0, start_n, end_n, amp, steps=20),
                        extra_wait=0.25)
        lines, ev, mark = sess.wait_since(mark)
        start_expect = (start_n[0] * W, start_n[1] * H)
        end_expect = (end_n[0] * W, end_n[1] * H)
        check_trajectory(chk, ev, f"mode2 swipe {idx}",
                         start=start_expect, expected_end=end_expect,
                         min_dx=180.0, max_step=80.0, curve_amp=18.0,
                         start_tol=30.0, end_tol=35.0)
        check_no_hover_flicker(chk, lines, f"mode2 swipe {idx}")
        if is_way:
            expect_rel = ((end_n[0] - start_n[0]) * W,
                          (end_n[1] - start_n[1]) * H)
            check_relative_no_spike(chk, ev, f"mode2 swipe {idx} relative",
                                    max_abs=100.0, min_count=3,
                                    expect_sum=expect_rel, sum_tol=80.0)


def test_mode3(chk, sess):
    is_way = sess.backend == "wayland"
    p0 = sess.current_pointer()
    shm0 = sess.read_cursor_shm()
    mark = sess.mark()
    # Include a tap right under the pointer, where the input region has
    # a small aperture for the external mouse.
    script = ["down 0 0.48 0.44", "nap 35", "up 0", "nap 40"]
    if sess.native and p0:
        script += [f"down 0 {p0[0] / sess.width:.6f} {p0[1] / sess.height:.6f}",
                   "nap 60", "up 0", "nap 40"]
    script += make_touch_curve(0, (0.44, 0.44), (0.56, 0.47), 0.04, steps=12)
    script += ["down 0 0.50 0.44", "down 1 0.52 0.45", "nap 35", "up 0", "up 1",
               "nap 50", "down 0 0.44 0.37", "nap 650", "up 0", "nap 50",
               "down 0 0.44 0.46", "down 1 0.55 0.46", "nap 40"]
    for i in range(1, 9):
        y = 0.46 - i * 0.015
        script += [f"move 0 0.44 {y:.4f}", f"move 1 0.55 {y:.4f}", "nap 20"]
    script += ["up 1", "up 0"]
    sess.send_touch(script, extra_wait=0.3)
    lines, ev, mark = sess.wait_since(mark)
    bad = [e for e in ev if e["kind"] in
           ("MOTION", "BUTTON", "ENTER", "LEAVE", "HOVER", "REL", "AXIS")]
    chk.check(len(bad) == 0, "mode3 empty taps, hold and swipes are inert",
              f"unexpected={bad[:5]}")
    p1 = sess.current_pointer()
    chk.check(p1 == p0, "mode3 touch does not move pointer", f"{p0} -> {p1}")
    shm1 = sess.read_cursor_shm()
    if shm0 and shm1:
        d = math.hypot(shm1[0] - shm0[0], shm1[1] - shm0[1])
        chk.check(d <= 0.5, "mode3 touch does not move cursor shm", f"d={d:.2f}")
    if sess.native:
        # A held background finger must not block a second finger on a
        # control. Read the virtual gamepad, not just the overlay log.
        if sess.open_gamepad():
            sess.drain_gamepad()
            mark = sess.mark()
            sess.send_touch(["down 0 0.47 0.44", "nap 40", "down 1 0.12 0.70",
                             "nap 45", "move 1 0.17 0.70", "nap 80",
                             "move 0 0.53 0.39", "nap 50", "up 0"])
            chk.check(sess.wait_gamepad(lambda x, y: abs(x) > 5000),
                      "mode3 joystick works alongside an empty touch")
            sess.send_touch(["up 1"])
            chk.check(sess.wait_gamepad(lambda x, y: abs(x) < 500 and abs(y) < 500),
                      "mode3 joystick returns to neutral")
            _, ev, _ = sess.wait_since(mark)
            chk.check(not any(e["kind"] in ("MOTION", "BUTTON", "REL", "AXIS")
                              for e in ev), "mode3 joystick does not drive mouse")
        else:
            chk.check(False, "mode3 gamepad output device found")
        for x, code, name in ((0.62, 0x110, "PRI"), (0.71, 0x111, "SEC")):
            mark = sess.mark()
            sess.send_touch([f"down 0 {x} 0.075", "nap 80", "up 0"])
            _, ev, _ = sess.wait_since(mark)
            click_pair(chk, ev, code, f"mode3 screen {name}",
                       expect_x=p0[0] if p0 else None,
                       expect_y=p0[1] if p0 else None, tol=3)
    # Physical mouse is smooth and clickable in mode3.
    for code, name in ((0x110, "left"), (0x111, "right")):
        mark = sess.mark()
        pre = ["move -2 0", "nap 25"] if name == "left" else []
        sess.send_mouse(pre + ["nap 20", f"click {name} 55"], extra_wait=0.22)
        lines, ev, mark = sess.wait_since(mark)
        click_pair(chk, ev, code, f"mode3 physical mouse {name} click")
        check_no_hover_flicker(chk, lines, f"mode3 physical {name}")
    check_middle_click_then_move(chk, sess, "mode3")
    start = sess.current_pointer()
    mark = sess.mark()
    sess.send_mouse(make_mouse_circle(radius=45, steps=24), extra_wait=0.25)
    lines, ev, mark = sess.wait_since(mark)
    check_circle_trajectory(chk, ev, "mode3 physical mouse circle",
                            center=None, start=start,
                            min_x_span=90.0, min_y_span=90.0,
                            min_radius=45.0, max_step=85.0,
                            start_tol=55.0, close_tol=65.0)
    check_no_hover_flicker(chk, lines, "mode3 physical circle")
    if is_way:
        check_relative_no_spike(chk, ev, "mode3 physical circle relative",
                                max_abs=100.0, min_count=6,
                                expect_sum=(0.0, 0.0), sum_tol=90.0)
    final = sess.current_pointer()
    shm = sess.read_cursor_shm()
    if shm and final:
        d = math.hypot(shm[0] - final[0], shm[1] - final[1])
        chk.check(d <= 8.0, "mode3 software cursor follows physical mouse",
                  f"shm={shm[:2]} pointer={final} d={d:.1f}")

    if sess.native and sess.gp_fd is not None:
        # The same aperture must not swallow a control under the pointer.
        target = (0.88 * sess.width, 0.76 * sess.height)
        pos = final
        for _ in range(8):
            if not pos or math.dist(pos, target) < 12:
                break
            dx, dy = target[0] - pos[0], target[1] - pos[1]
            steps = max(1, int(max(abs(dx), abs(dy)) / 14))
            sess.send_mouse([f"move {round(dx * .77 / steps)} {round(dy * .77 / steps)}",
                             "nap 20"] * steps, extra_wait=0.1)
            pos = sess.current_pointer()
        chk.check(pos and math.dist(pos, target) < 12,
                  "mode3 pointer positioned over A", f"pointer={pos} target={target}")
        if not pos or math.dist(pos, target) >= 12:
            return
        x, y = pos
        sess.drain_gamepad()
        sess.gp_hist.clear()
        mark = sess.mark()
        sess.send_touch([f"down 0 {x / sess.width:.6f} {y / sess.height:.6f}",
                         "nap 90", "up 0"])
        _, ev, _ = sess.wait_since(mark)
        sess.drain_gamepad()
        keys = [v for name, v in sess.gp_hist if name == "south"]
        chk.check(keys == [1, 0], "mode3 screen A under cursor presses and releases",
                  f"BTN_SOUTH={keys}")
        chk.check(not any(e["kind"] in ("MOTION", "BUTTON", "REL", "AXIS")
                          for e in ev), "mode3 screen A does not leak a mouse event")


def test_concurrency(chk, sess, label):
    if not sess.open_gamepad():
        chk.check(False, f"{label}: gamepad output device found")
        return
    chk.check(True, f"{label}: gamepad output device found")
    W, H = sess.width, sess.height
    joy_down = (0.12, 0.70)
    joy_move = (0.16, 0.70)
    # Order A: screen touchpad first, hold it, then add joystick.
    sess.drain_gamepad()
    mark = sess.mark()
    p0 = sess.current_pointer()
    lines = make_touch_curve(0, (0.45, 0.44), (0.51, 0.44), 0.03,
                             steps=12, release=False)
    lines.append("nap 50")
    sess.send_touch(lines, extra_wait=0.18)
    _, ev, mark = sess.wait_since(mark)
    seg = motions(ev)
    chk.check(len(seg) >= 3 and math.hypot(seg[-1][0] - p0[0], seg[-1][1] - p0[1]) > 40.0,
              f"{label} orderA: touchpad moves before joystick",
              f"motions={len(seg)} p0={p0} last={seg[-1] if seg else None}")
    # Add joystick finger while slot0 remains held.
    sess.send_touch([f"down 1 {joy_down[0]:.4f} {joy_down[1]:.4f}", "nap 50",
                     f"move 1 {joy_move[0]:.4f} {joy_move[1]:.4f}", "nap 180"], extra_wait=0.12)
    ok = sess.wait_gamepad(lambda x, y: abs(x) > 5000, timeout=1.2)
    chk.check(ok, f"{label} orderA: joystick axis active", f"ABS_X={sess.gp_x}")
    # Continue moving slot0 while joystick is held.
    mark = sess.mark()
    p_before = sess.current_pointer()
    lines = []
    for i in range(1, 9):
        t = i / 8.0
        lines.append(f"move 0 {0.51 + 0.05 * t:.6f} {0.44 + 0.02 * math.sin(math.pi * t):.6f}")
        lines.append("nap 14")
    lines.append("nap 80")
    sess.send_touch(lines, extra_wait=0.2)
    _, ev, mark = sess.wait_since(mark)
    seg = motions(ev)
    chk.check(len(seg) >= 2 and math.hypot(seg[-1][0] - p_before[0], seg[-1][1] - p_before[1]) > 30.0,
              f"{label} orderA: touchpad still moves while joystick held",
              f"motions={len(seg)} before={p_before} last={seg[-1] if seg else None}")
    sess.drain_gamepad()
    chk.check(abs(sess.gp_x) > 5000, f"{label} orderA: joystick stays active",
              f"ABS_X={sess.gp_x}")
    mark = sess.mark()
    sess.send_touch(["up 0", "up 1", "nap 150"], extra_wait=0.15)
    sess.wait_since(mark)
    ok = sess.wait_gamepad(lambda x, y: abs(x) < 500, timeout=1.0)
    chk.check(ok, f"{label} orderA: joystick releases to neutral", f"ABS_X={sess.gp_x}")

    # Order B: joystick first, hold it, then add screen touchpad.
    sess.drain_gamepad()
    sess.send_touch([f"down 1 {joy_down[0]:.4f} {joy_down[1]:.4f}", "nap 50",
                     f"move 1 {joy_move[0]:.4f} {joy_move[1]:.4f}", "nap 180"], extra_wait=0.12)
    ok = sess.wait_gamepad(lambda x, y: abs(x) > 5000, timeout=1.2)
    chk.check(ok, f"{label} orderB: joystick axis active first", f"ABS_X={sess.gp_x}")
    mark = sess.mark()
    p_before = sess.current_pointer()
    lines = make_touch_curve(0, (0.45, 0.44), (0.52, 0.44), 0.035,
                             steps=12, release=False)
    lines.append("nap 60")
    sess.send_touch(lines, extra_wait=0.18)
    _, ev, mark = sess.wait_since(mark)
    seg = motions(ev)
    chk.check(len(seg) >= 3 and math.hypot(seg[-1][0] - p_before[0], seg[-1][1] - p_before[1]) > 40.0,
              f"{label} orderB: touchpad moves while joystick held",
              f"motions={len(seg)} before={p_before} last={seg[-1] if seg else None}")
    sess.drain_gamepad()
    chk.check(abs(sess.gp_x) > 5000, f"{label} orderB: joystick remains active",
              f"ABS_X={sess.gp_x}")
    mark = sess.mark()
    sess.send_touch(["up 0", "up 1", "nap 150"], extra_wait=0.15)
    sess.wait_since(mark)
    ok = sess.wait_gamepad(lambda x, y: abs(x) < 500, timeout=1.0)
    chk.check(ok, f"{label} orderB: joystick releases to neutral", f"ABS_X={sess.gp_x}")


def test_lock_relative(chk, sess):
    # Wait for pointer lock activation.
    deadline = time.time() + 2.0
    locked = False
    while time.time() < deadline:
        txt = "\n".join(sess.read_all_lines())
        if re.search(r"EVENT .* LOCKED", txt):
            locked = True
            break
        # Move once to make sure pointer focus enters the surface.
        sess.send_mouse(["nap 10", "move 1 0"], extra_wait=0.05)
        time.sleep(0.1)
    chk.check(locked, "relative lock: pointer constraint locked")
    mark = sess.mark()
    sess.send_mouse(["move 2 1", "nap 15", "move 2 1", "nap 15",
                     "move 2 -1", "nap 15", "move 2 -1", "nap 15",
                     "move 2 1", "nap 15", "move 2 1", "nap 15"], extra_wait=0.25)
    lines, ev, mark = sess.wait_since(mark)
    check_relative(chk, ev, "relative lock physical mouse", min_count=3, min_sum_dx=3.0)


def test_mode2_grab(chk, sess):
    """XWayland under an active X11 pointer grab (games/Proton SetCapture).

    Absolute touch warps are ignored while another X client holds the X grab.
    Touch taps must still move the grabbed pointer to the tapped point and
    click there, and later external-mouse circles must stay aligned without
    snapping back to the old pointer position.
    """
    W, H = sess.width, sess.height
    targets = [(0.38, 0.42), (0.68, 0.54)]
    for idx, (nx, ny) in enumerate(targets):
        ex, ey = nx * W, ny * H
        mark = sess.mark()
        sess.send_touch([f"down 0 {nx:.6f} {ny:.6f}", "nap 35", "up 0"],
                        extra_wait=0.22)
        lines, ev, mark = sess.wait_since(mark)
        click_pair(chk, ev, 0x110, f"grab mode2 screen tap {idx}",
                   expect_x=ex, expect_y=ey, tol=25.0)
        p = sess.current_pointer()
        chk.check(p is not None and
                  math.hypot(p[0] - ex, p[1] - ey) <= 25.0,
                  f"grab mode2 pointer at tap {idx}",
                  f"pointer={p} want=({ex:.1f},{ey:.1f})")
        shm = sess.read_cursor_shm()
        if shm and p:
            d = math.hypot(shm[0] - p[0], shm[1] - p[1])
            chk.check(d <= 12.0, f"grab mode2 cursor shm matches tap {idx}",
                      f"shm=({shm[0]:.1f},{shm[1]:.1f}) pointer=({p[0]:.1f},{p[1]:.1f}) d={d:.1f}")
    p_start = sess.current_pointer()
    mark = sess.mark()
    circle = make_mouse_circle(radius=45, steps=24)
    sess.send_mouse(circle * 3, extra_wait=0.3)
    lines, ev, mark = sess.wait_since(mark, quiet=0.25, timeout=3.0)
    ms = motions(ev)
    chk.check(len(ms) >= 20, "grab mode2 external mouse circles: samples",
              f"count={len(ms)}")
    p_end = sess.current_pointer()
    if p_start and p_end:
        drift = math.hypot(p_end[0] - p_start[0], p_end[1] - p_start[1])
        chk.check(drift <= 90.0, "grab mode2 circles close near last tap",
                  f"start={p_start} end={p_end} drift={drift:.1f}")
        shm = sess.read_cursor_shm()
        if shm:
            d = math.hypot(shm[0] - p_end[0], shm[1] - p_end[1])
            chk.check(d <= 12.0, "grab mode2 circles stay cursor-aligned",
                      f"shm=({shm[0]:.1f},{shm[1]:.1f}) pointer=({p_end[0]:.1f},{p_end[1]:.1f}) d={d:.1f}")


def parse_probe_events(lines):
    events = []
    for raw in lines:
        line = raw.strip()
        m = re.match(r"PROBE_([A-Z_]+)\b(.*)", line)
        if not m:
            continue
        tag = m.group(1)
        fields = {k: v for k, v in
                  re.findall(r"([A-Za-z0-9_]+)=([^\s]+)", m.group(2))}
        if tag == "MOTION" and "x" in fields and "y" in fields:
            events.append({"kind": "MOTION", "t": 0.0,
                           "f": {"x": fields["x"], "y": fields["y"],
                                 "hover": "1",
                                 "mode": fields.get("mode", "gui")}})
        elif tag == "CAMERA":
            events.append({"kind": "CAMERA", "t": 0.0, "f": fields})
        elif tag == "MODE":
            events.append({"kind": "MODE", "t": 0.0, "f": fields})
        elif tag == "BUTTON":
            events.append({"kind": "BUTTON", "t": 0.0, "f": fields})
        elif tag == "AXIS":
            events.append({"kind": "AXIS", "t": 0.0, "f": fields})
    return events


def probe_mode_sequence(lines):
    seq = []
    for line in lines:
        m = re.match(r"PROBE_MODE mode=(gui|camera)\b", line.strip())
        if m:
            seq.append(m.group(1))
    return seq


def check_probe_cursor_visible(chk, sess, p, bg, W, H, label):
    """Verify the overlay software cursor is visibly drawn near p.

    The Windows probe fills its GUI with a flat background color.  A hidden
    overlay software cursor leaves that region pure background; a visible
    cursor produces a cluster of non-background pixels at the reported
    pointer position.
    """
    px = int(round(p[0]))
    py = int(round(p[1]))
    x0 = max(0, px - 24)
    y0 = max(0, py - 24)
    x1 = min(W, px + 160)
    y1 = min(H, py + 160)
    if x1 <= x0 or y1 <= y0:
        chk.check(False, f"{label}: screenshot region", f"pointer=({px},{py})")
        return
    try:
        rx0, ry0, rw, rh, rgb = sess.capture_inner_region(
            x0, y0, x1 - x0, y1 - y0,
            label=re.sub(r"[^A-Za-z0-9_]+", "_", label))
    except Exception as exc:
        chk.check(False, f"{label}: screenshot captured", repr(exc))
        return
    total = rw * rh
    bg_count = 0
    hits = []
    lx = px - rx0
    ly = py - ry0
    for yy in range(rh):
        base = yy * rw * 3
        for xx in range(rw):
            i = base + xx * 3
            r = rgb[i]
            g = rgb[i + 1]
            b = rgb[i + 2]
            if abs(r - bg[0]) <= 25 and abs(g - bg[1]) <= 25 and abs(b - bg[2]) <= 25:
                bg_count += 1
            else:
                hits.append((xx, yy))
    chk.check(bg_count >= total * 0.35, f"{label}: screenshot background sampled",
              f"bg={bg_count}/{total} color={bg}")
    chk.check(len(hits) >= 40, f"{label}: cursor pixels rendered",
              f"non-background pixels={len(hits)}")
    if hits:
        nearest = min(math.hypot(xx - lx, yy - ly) for xx, yy in hits)
        chk.check(nearest <= 32.0, f"{label}: cursor at reported pointer",
                  f"nearest non-bg pixel={nearest:.1f} from ({lx},{ly})")


def check_probe_cursor_hidden(chk, sess, p, bg, W, H, label):
    """Verify no software cursor is drawn near p (flat GUI background only)."""
    px = int(round(p[0]))
    py = int(round(p[1]))
    x0 = max(0, px - 24)
    y0 = max(0, py - 24)
    x1 = min(W, px + 160)
    y1 = min(H, py + 160)
    if x1 <= x0 or y1 <= y0:
        chk.check(False, f"{label}: screenshot region", f"pointer=({px},{py})")
        return
    try:
        rx0, ry0, rw, rh, rgb = sess.capture_inner_region(
            x0, y0, x1 - x0, y1 - y0,
            label=re.sub(r"[^A-Za-z0-9_]+", "_", label))
    except Exception as exc:
        chk.check(False, f"{label}: screenshot captured", repr(exc))
        return
    total = rw * rh
    bg_count = 0
    non_bg = 0
    for yy in range(rh):
        base = yy * rw * 3
        for xx in range(rw):
            i = base + xx * 3
            if (abs(rgb[i] - bg[0]) <= 25 and
                    abs(rgb[i + 1] - bg[1]) <= 25 and
                    abs(rgb[i + 2] - bg[2]) <= 25):
                bg_count += 1
            else:
                non_bg += 1
    chk.check(bg_count >= total * 0.35, f"{label}: screenshot background sampled",
              f"bg={bg_count}/{total} color={bg}")
    chk.check(non_bg <= 4, f"{label}: cursor pixels hidden",
              f"non-background pixels={non_bg}")


def probe_camera_deltas(lines):
    vals = []
    for e in parse_probe_events(lines):
        if e["kind"] == "CAMERA":
            vals.append((float(e["f"].get("dx", "0")),
                         float(e["f"].get("dy", "0"))))
    return vals


def probe_button_events(lines):
    return [e for e in parse_probe_events(lines) if e["kind"] == "BUTTON"]


def check_camera_no_spike(chk, lines, label, max_step=100.0):
    vals = probe_camera_deltas(lines)
    mx = max((math.hypot(dx, dy) for dx, dy in vals), default=0.0)
    chk.check(mx <= max_step, f"{label}: no camera snap",
              f"max step={mx:.1f} limit={max_step} vals={vals[:12]}")
    return vals


def test_camera_gestures(chk, sess):
    """Camera look must stay continuous across touch/mouse transitions.

    Covers the real pointer-lock failure modes that the older camera test
    missed because it only started a single small circle near the pointer:
    - a touch-down far from the current pointer center,
    - two fingers landing at very different points,
    - two consecutive two-finger swipes at different landing points,
    - a finger slide combined with external-mouse motion,
    - long press (stationary and sliding) in camera mode must not click
      (mode 2 right click / mode 1 hold-to-drag left button).
    """
    lines = sess.read_all_lines()
    ready = next((l for l in reversed(lines) if l.startswith("READY ")),
                 sess.ready_line)
    m = re.search(r"READY W=(\d+) H=(\d+).*bg=(\d+),(\d+),(\d+)", ready)
    chk.check(m is not None, "camera-gestures READY line parsed", ready)
    if m:
        W, H = int(m.group(1)), int(m.group(2))
    else:
        W, H = 1524, 1016
    sess.width, sess.height = W, H
    lines = sess.wait_until(
        lambda ls: "camera" in probe_mode_sequence(ls), timeout=8.0)
    entered = "camera" in probe_mode_sequence(lines)
    chk.check(entered, "camera-gestures enters camera mode",
              f"sequence={probe_mode_sequence(lines)}")
    if not entered:
        return
    time.sleep(0.12)

    def gesture(label, touch_script, mouse_script=None, release=None,
                extra_wait=0.25):
        mark = sess.mark()
        sess.send_touch(touch_script, extra_wait=extra_wait)
        if mouse_script:
            sess.send_mouse(mouse_script, extra_wait=extra_wait)
        if release:
            sess.send_touch(release, extra_wait=0.16)
        time.sleep(0.10)
        new_lines = sess.read_all_lines()[mark:]
        return new_lines

    # 1) Single swipe landing far from the pointer center must not warp the
    # camera on touchdown.
    far = make_touch_curve(0, (0.33, 0.36), (0.43, 0.38),
                           0.012, steps=8, hold_ms=12, release=True)
    new = gesture("single-far", far, extra_wait=0.28)
    vals = check_camera_no_spike(chk, new, "camera-gestures single far landing")
    if sess.mode == "touchscreen":
        chk.check(len(vals) >= 2,
                  "camera-gestures single far landing moves camera",
                  f"vals={vals[:10]}")

    # 2) Two fingers landing at different points, then one slides and the
    # other remains down.  The second finger must not yank the camera.
    script = ["down 0 0.34 0.36", "nap 30",
              "down 1 0.63 0.52", "nap 30"]
    for i in range(1, 7):
        t = i / 6.0
        script += [f"move 0 {0.34 + 0.06 * t:.4f} {0.36:.4f}", "nap 14",
                   f"move 1 {0.63 + 0.04 * t:.4f} {0.52:.4f}", "nap 14"]
    script += ["up 0", "nap 30",
               "move 1 0.68 0.53", "nap 25", "up 1"]
    new = gesture("two-finger-diff-landing", script, extra_wait=0.28)
    vals = check_camera_no_spike(chk, new,
                                 "camera-gestures two-finger different landing")
    chk.check(len(axes(parse_probe_events(new))) >= 1,
              "camera-gestures two-finger different landing scrolls wheel",
              f"axes={axes(parse_probe_events(new))[:8]}")

    # 3) Two consecutive two-finger swipes at different landing points.
    def two_finger_swipe(x, y, dx, steps=6):
        out = [f"down 0 {x:.4f} {y:.4f}", "nap 20",
               f"down 1 {x + 0.04:.4f} {y + 0.04:.4f}", "nap 20"]
        for i in range(1, steps + 1):
            t = i / float(steps)
            out += [f"move 0 {x + dx * t:.4f} {y:.4f}", "nap 14",
                    f"move 1 {x + 0.04 + dx * t:.4f} {y + 0.04:.4f}",
                    "nap 14"]
        out += ["up 1", "nap 20", "up 0", "nap 100"]
        return out
    script = (two_finger_swipe(0.34, 0.36, 0.08) +
              two_finger_swipe(0.52, 0.50, 0.08))
    new = gesture("two-finger-swipes", script, extra_wait=0.30)
    vals = check_camera_no_spike(chk, new,
                                 "camera-gestures two-finger swipes")
    chk.check(len(axes(parse_probe_events(new))) >= 2,
              "camera-gestures two-finger swipes scroll wheel",
              f"axes={axes(parse_probe_events(new))[:10]}")

    # 4) Finger slide combined with external-mouse motion while still down.
    slide = make_touch_curve(0, (0.42, 0.42), (0.50, 0.44),
                             0.012, steps=8, hold_ms=12, release=False)
    new = gesture("slide-plus-mouse", slide,
                  mouse_script=["move 25 0", "nap 20", "move 25 0"],
                  release=["up 0"], extra_wait=0.22)
    vals = check_camera_no_spike(chk, new,
                                 "camera-gestures finger slide plus mouse")
    if sess.mode == "touchscreen" or sess.backend == "x11":
        chk.check(len(vals) >= 2,
                  "camera-gestures finger slide plus mouse moves camera",
                  f"vals={vals[:10]}")

    # 5) Middle-button click followed by external-mouse movement must keep
    # delivering smooth camera motion (XWayland probe; the Wayland camera
    # probe does not expose a blank X cursor for lock detection).
    if sess.backend == "x11":
        mark = sess.mark()
        sess.send_mouse(["nap 15", "click middle 55", "nap 20",
                         "move -18 8", "nap 25", "move 6 0"],
                        extra_wait=0.30)
        time.sleep(0.10)
        new = sess.read_all_lines()[mark:]
        btns = probe_button_events(new)
        sequence = [(e["f"].get("b"), e["f"].get("state")) for e in btns]
        chk.check(sequence == [("0x112", "down"), ("0x112", "up")],
                  "camera-gestures middle click down/up",
                  f"buttons={[(e['f'].get('b'), e['f'].get('state')) for e in btns]}")
        vals = check_camera_no_spike(chk, new,
                                     "camera-gestures mouse moves after middle click")
        chk.check(len(vals) >= 1,
                  "camera-gestures mouse moves camera after middle click",
                  f"vals={vals[:10]}")

    # 6) Long press in camera mode must not trigger any click/drag button.
    # XWayland grab detection is the camera/pointer-lock signal used by the
    # native implementation; Wayland probe camera is covered for motion but
    # not button injection in the same grab path.
    if sess.backend == "x11":
        new = gesture("long-press-stationary",
                      ["down 0 0.40 0.42", "nap 1200", "up 0"],
                      extra_wait=0.30)
        btns = probe_button_events(new)
        chk.check(not btns,
                  "camera-gestures long press emits no mouse buttons",
                  f"buttons={[(e['f'].get('b'), e['f'].get('state')) for e in btns]}")
        right = [e for e in btns if e["f"].get("b") == "0x111"]
        left = [e for e in btns if e["f"].get("b") == "0x110"]
        chk.check(not right,
                  "camera-gestures long press does not trigger right click",
                  f"right={len(right)}")
        chk.check(not left,
                  "camera-gestures long press does not trigger left drag",
                  f"left={len(left)}")

        slide_hold = ["down 0 0.40 0.42", "nap 1150"]
        for i in range(1, 7):
            slide_hold += [f"move 0 {0.40 + 0.015 * i:.4f} 0.42", "nap 14"]
        slide_hold += ["up 0"]
        new = gesture("long-press-slide", slide_hold, extra_wait=0.30)
        btns = probe_button_events(new)
        chk.check(not btns,
                  "camera-gestures long-press slide emits no mouse buttons",
                  f"buttons={[(e['f'].get('b'), e['f'].get('state')) for e in btns]}")
        vals = check_camera_no_spike(chk, new,
                                     "camera-gestures long-press slide")
        chk.check(len(vals) >= 1,
                  "camera-gestures long-press slide still moves camera",
                  f"vals={vals[:10]}")

        if not sess.native:
            # A host touch can hide the pointer until the next button.
            # Check both the first stationary click and the next normal one.
            for name, code in (("left", "0x110"), ("right", "0x111")):
                mark = sess.mark()
                sess.send_touch(make_touch_curve(0, (.42, .42), (.49, .42),
                                                 0, steps=6), extra_wait=.12)
                sess.send_mouse([f"click {name} 55", "nap 80", f"click {name} 55"],
                                extra_wait=.20)
                btns = probe_button_events(sess.read_all_lines()[mark:])
                sequence = [(e["f"].get("b"), e["f"].get("state")) for e in btns]
                chk.check(sequence == [(code, "down"), (code, "up")] * 2,
                          f"camera-gestures two {name} clicks after touch",
                          f"buttons={sequence}")


def test_camera_gui(chk, sess):
    lines = sess.read_all_lines()
    ready = next((l for l in reversed(lines) if l.startswith("READY ")),
                 sess.ready_line)
    m = re.search(r"READY W=(\d+) H=(\d+).*bg=(\d+),(\d+),(\d+)", ready)
    chk.check(m is not None, "camera probe READY line parsed", ready)
    if m:
        W, H = int(m.group(1)), int(m.group(2))
        bg = (int(m.group(3)), int(m.group(4)), int(m.group(5)))
    else:
        W, H = 3048, 2032
        bg = (24, 160, 120)
    sess.width, sess.height = W, H

    # The probe auto-enters camera mode shortly after READY.
    lines = sess.wait_until(lambda ls: "camera" in probe_mode_sequence(ls),
                            timeout=8.0)
    seq = probe_mode_sequence(lines)
    chk.check("camera" in seq, "camera probe enters camera mode",
              f"sequence={seq}")
    if "camera" not in seq:
        return
    ci = seq.index("camera")
    chk.check("gui" in seq[:ci], "camera probe starts in GUI before camera",
              f"sequence={seq}")

    # Move the camera with touchpad look while hidden/captured.
    cam_mark = sess.mark()
    sess.send_touch(make_touch_circle(0, 0.50, 0.45, 0.035, 0.052,
                                      steps=20), extra_wait=0.22)
    sess.wait_since(cam_mark, quiet=0.2, timeout=1.5)

    # Wait for the automatic camera -> GUI transition.
    def gui_after_camera(ls):
        ms = probe_mode_sequence(ls)
        if "camera" not in ms:
            return False
        last_cam = len(ms) - 1 - ms[::-1].index("camera")
        return "gui" in ms[last_cam + 1:]
    lines = sess.wait_until(gui_after_camera, timeout=8.0)
    returned = gui_after_camera(lines)
    chk.check(returned, "camera probe returns from camera to GUI",
              f"sequence={probe_mode_sequence(lines)}")
    if not returned:
        return

    events = parse_probe_events(lines)
    cam_events = [e for e in events if e["kind"] == "CAMERA"]
    dx_vals = [float(e["f"].get("dx", "0")) for e in cam_events]
    dy_vals = [float(e["f"].get("dy", "0")) for e in cam_events]
    chk.check(len(cam_events) >= 3, "camera mode touch motion samples",
              f"count={len(cam_events)}")
    chk.check(any(v >= 2 for v in dx_vals) and any(v <= -2 for v in dx_vals),
              "camera mode touch moves camera x both ways",
              f"dx={dx_vals[:16]}")
    chk.check(any(v >= 2 for v in dy_vals) and any(v <= -2 for v in dy_vals),
              "camera mode touch moves camera y both ways",
              f"dy={dy_vals[:16]}")

    idx_cam = max(i for i, e in enumerate(events)
                  if e["kind"] == "MODE" and e["f"].get("mode") == "camera")
    gui_indices = [i for i in range(idx_cam + 1, len(events))
                   if events[i]["kind"] == "MODE" and
                   events[i]["f"].get("mode") == "gui"]
    chk.check(bool(gui_indices), "camera GUI mode event after camera")
    if not gui_indices:
        return
    gui_ev = events[gui_indices[0]]
    p_gui0 = (float(gui_ev["f"].get("x", W / 2.0)),
              float(gui_ev["f"].get("y", H / 2.0)))
    chk.check(int(gui_ev["f"].get("shown", "0")) == 1,
              "camera GUI reports cursor shown after camera", str(gui_ev["f"]))
    # Give the compositor a moment to tear down a pointer constraint/lock
    # before injecting GUI touch input.
    time.sleep(0.18)

    # After returning from an XWayland game camera, the overlay cursor must
    # immediately be visible at the reported GUI pointer position (no waiting
    # for the next real pointer movement).
    if sess.backend == "x11" and not sess.native:
        time.sleep(0.12)
        check_probe_cursor_visible(chk, sess, p_gui0, bg, W, H,
                                   "camera GUI cursor visible immediately after camera")

    if sess.mode != "touchscreen":
        # Touchpad movement after returning to GUI must move the cursor and make
        # the overlay software cursor visibly appear at the reported pointer.
        mark = sess.mark()
        sess.send_touch(make_touch_circle(0, 0.50, 0.45, 0.035, 0.052,
                                          steps=24), extra_wait=0.25)
        new_lines, _, _ = sess.wait_since(mark, quiet=0.2, timeout=3.5)
        events_gui = parse_probe_events(new_lines)
        gui_ms = [e for e in events_gui if e["kind"] == "MOTION" and
                  e["f"].get("mode", "gui") == "gui"]
        chk.check(len(gui_ms) >= 8, "camera GUI touch motion after camera",
                  f"count={len(gui_ms)}")
        check_circle_trajectory(chk, events_gui, "camera GUI touch circle",
                                center=p_gui0, start=p_gui0,
                                min_x_span=120.0 * (W / 3048.0 if sess.native else 1.0),
                                min_y_span=120.0 * (H / 2032.0 if sess.native else 1.0),
                                min_radius=45.0 * (W / 3048.0 if sess.native else 1.0),
                                max_step=90.0,
                                start_tol=75.0, close_tol=70.0,
                                min_sweep=4.5)
        chk.check(not any(e["kind"] == "CAMERA" for e in events_gui),
                  "camera GUI touch does not trigger camera motion")
        if not gui_ms:
            return
        p_touch = (float(gui_ms[-1]["f"]["x"]), float(gui_ms[-1]["f"]["y"]))
        if not sess.native:
            shm = sess.read_cursor_shm()
            chk.check(shm is not None, "camera cursor shm readable")
            if shm:
                d = math.hypot(shm[0] - p_touch[0], shm[1] - p_touch[1])
                chk.check(d <= 12.0, "camera touch cursor shm matches GUI pointer",
                          f"shm=({shm[0]:.1f},{shm[1]:.1f}) pointer=({p_touch[0]:.1f},{p_touch[1]:.1f}) d={d:.1f}")
            check_probe_cursor_visible(chk, sess, p_touch, bg, W, H,
                                        "camera GUI touch cursor visible")
    else:
        p_touch = p_gui0

    # External mouse movement continues from the touch position without a
    # snap, and both the app pointer, shared cursor and visible overlay cursor
    # agree on the new position.
    mark = sess.mark()
    # Move away from the parked right-edge host pointer first so both axes
    # report relative motion on this initial physical-mouse move.
    sess.send_mouse(["move -18 8", "nap 25", "move -6 0"], extra_wait=0.25)
    mouse_lines, _, _ = sess.wait_since(mark, quiet=0.2, timeout=2.0)
    events_m = parse_probe_events(mouse_lines)
    ms_m = [e for e in events_m if e["kind"] == "MOTION" and
            e["f"].get("mode", "gui") == "gui"]
    chk.check(len(ms_m) >= 1, "camera GUI external mouse motion after touch",
              f"count={len(ms_m)}")
    if not ms_m:
        return
    p_mouse = (float(ms_m[-1]["f"]["x"]), float(ms_m[-1]["f"]["y"]))
    dx = p_mouse[0] - p_touch[0]
    dy = p_mouse[1] - p_touch[1]
    moved = math.hypot(dx, dy)
    chk.check(moved >= 8.0,
              "camera external mouse moves GUI pointer",
              f"dx={dx:.1f} dy={dy:.1f} moved={moved:.1f} from {p_touch} to {p_mouse}")
    first = (float(ms_m[0]["f"]["x"]), float(ms_m[0]["f"]["y"]))
    jump = math.hypot(first[0] - p_touch[0], first[1] - p_touch[1])
    chk.check(jump <= 120.0, "camera external mouse no cursor snap",
              f"first={first} prev={p_touch} jump={jump:.1f}")
    if not sess.native:
        shm2 = sess.read_cursor_shm()
        if shm2:
            d2 = math.hypot(shm2[0] - p_mouse[0], shm2[1] - p_mouse[1])
            chk.check(d2 <= 12.0,
                      "camera external mouse cursor shm matches GUI pointer",
                      f"shm=({shm2[0]:.1f},{shm2[1]:.1f}) pointer=({p_mouse[0]:.1f},{p_mouse[1]:.1f}) d={d2:.1f}")
        check_probe_cursor_visible(chk, sess, p_mouse, bg, W, H,
                                    "camera external mouse cursor visible")

    # Idle auto-hide: after the configured inactivity interval the software
    # cursor disappears, and the next real mouse movement shows it again.
    try:
        idle_ms = int(os.environ.get("T2K_CURSOR_IDLE_HIDE_MS", "3000"))
    except ValueError:
        idle_ms = 3000
    if not sess.native and 0 < idle_ms <= 15000:
        time.sleep(idle_ms / 1000.0 + 0.45)
        check_probe_cursor_hidden(chk, sess, p_mouse, bg, W, H,
                                  "camera cursor auto-hidden after idle")
        mark = sess.mark()
        sess.send_mouse(["move 18 8", "nap 25", "move 6 0"], extra_wait=0.25)
        wake_lines, _, _ = sess.wait_since(mark, quiet=0.2, timeout=2.0)
        wake_events = parse_probe_events(wake_lines)
        wake_ms = [e for e in wake_events if e["kind"] == "MOTION" and
                   e["f"].get("mode", "gui") == "gui"]
        chk.check(len(wake_ms) >= 1, "camera mouse motion after idle",
                  f"count={len(wake_ms)}")
        if wake_ms:
            p_wake = (float(wake_ms[-1]["f"]["x"]),
                      float(wake_ms[-1]["f"]["y"]))
            moved2 = math.hypot(p_wake[0] - p_mouse[0],
                                p_wake[1] - p_mouse[1])
            chk.check(moved2 >= 8.0, "camera idle cursor reappears on motion",
                      f"moved={moved2:.1f} from {p_mouse} to {p_wake}")
            shm3 = sess.read_cursor_shm()
            if shm3:
                d3 = math.hypot(shm3[0] - p_wake[0], shm3[1] - p_wake[1])
                chk.check(d3 <= 12.0,
                          "camera idle wake cursor shm matches GUI pointer",
                          f"shm=({shm3[0]:.1f},{shm3[1]:.1f}) pointer=({p_wake[0]:.1f},{p_wake[1]:.1f}) d={d3:.1f}")
            check_probe_cursor_visible(chk, sess, p_wake, bg, W, H,
                                       "camera cursor visible after idle wake")


def test_camera_cycles(chk, sess, cycles=3):
    """Stress repeated camera -> GUI returns.

    Checks all three historically flaky states after each return:
    - cursor exists / is immediately visible (not hidden)
    - reported pointer follows actual touchpad and external-mouse movement
    - app pointer, shared software cursor (nested) and visible cursor agree
    """
    W, H = 3048, 2032
    bg = (24, 160, 120)
    ready_checked = False

    def update_geometry(ls):
        nonlocal W, H, bg, ready_checked
        ready = next((l for l in reversed(ls) if l.startswith("READY ")),
                     sess.ready_line)
        m = re.search(r"READY W=(\d+) H=(\d+).*bg=(\d+),(\d+),(\d+)", ready)
        if not ready_checked:
            chk.check(m is not None, "camera cycles READY line parsed", ready)
            ready_checked = True
        if m:
            W, H = int(m.group(1)), int(m.group(2))
            bg = (int(m.group(3)), int(m.group(4)), int(m.group(5)))
        sess.width, sess.height = W, H

    def cam_count(ls):
        return probe_mode_sequence(ls).count("camera")

    def gui_after_latest_camera(ls, want):
        seq = probe_mode_sequence(ls)
        if seq.count("camera") < want:
            return False
        last_cam = len(seq) - 1 - seq[::-1].index("camera")
        return "gui" in seq[last_cam + 1:]

    for c in range(cycles):
        want = c + 1
        lines = sess.wait_until(lambda ls, w=want: cam_count(ls) >= w,
                                timeout=10.0)
        chk.check(cam_count(lines) >= want,
                  f"camera cycle {c+1}: enters camera mode",
                  f"sequence={probe_mode_sequence(lines)}")
        lines = sess.wait_until(
            lambda ls, w=want: gui_after_latest_camera(ls, w),
            timeout=8.0)
        update_geometry(lines)
        returned = gui_after_latest_camera(lines, want)
        chk.check(returned, f"camera cycle {c+1}: returns to GUI",
                  f"sequence={probe_mode_sequence(lines)}")
        if not returned:
            return
        events = parse_probe_events(lines)
        cam_idx = max(i for i, e in enumerate(events)
                      if e["kind"] == "MODE" and
                      e["f"].get("mode") == "camera")
        gui_ev = next((e for e in events[cam_idx + 1:]
                       if e["kind"] == "MODE" and
                       e["f"].get("mode") == "gui"), None)
        chk.check(gui_ev is not None,
                  f"camera cycle {c+1}: GUI mode event after camera")
        if gui_ev is None:
            return
        chk.check(int(gui_ev["f"].get("shown", "0")) == 1,
                  f"camera cycle {c+1}: probe reports cursor shown",
                  str(gui_ev["f"]))
        p0 = (float(gui_ev["f"].get("x", W / 2.0)),
              float(gui_ev["f"].get("y", H / 2.0)))
        time.sleep(0.10)

        # Cursor must be immediately visible after camera return (not the
        # old hide-until-first-motion behavior).
        if sess.backend == "x11" and not sess.native:
            check_probe_cursor_visible(
                chk, sess, p0, bg, W, H,
                f"camera cycle {c+1}: cursor visible immediately")

        # Touchpad drag after return must actually move the pointer to the
        # expected location (catches both missing cursor and stale pointer).
        # Alternate directions so long stress runs never pin the cursor to an
        # output edge (Wayland camera mode does not warp the pointer back).
        sign = 1.0 if c % 2 == 0 else -1.0
        tx_delta, ty_delta = 0.04 * sign, 0.02 * sign
        mark = sess.mark()
        lines_touch = ["down 0 0.52 0.42", "nap 20"]
        for i in range(1, 7):
            t = i / 6.0
            lines_touch += [
                f"move 0 {0.52 + tx_delta * t:.6f} {0.42 + ty_delta * t:.6f}",
                "nap 12",
            ]
        lines_touch += ["nap 20", "up 0"]
        sess.send_touch(lines_touch, extra_wait=0.14)
        new_lines, _, _ = sess.wait_since(mark, quiet=0.12, timeout=1.2)
        ev_gui = parse_probe_events(new_lines)
        ms = [e for e in ev_gui if e["kind"] == "MOTION" and
              e["f"].get("mode", "gui") == "gui"]
        chk.check(len(ms) >= 1,
                  f"camera cycle {c+1}: touchpad motion after return",
                  f"count={len(ms)}")
        if not ms:
            continue
        p_touch = (float(ms[-1]["f"]["x"]), float(ms[-1]["f"]["y"]))
        ex_dx, ex_dy = tx_delta * W, ty_delta * H
        got_dx = p_touch[0] - p0[0]
        got_dy = p_touch[1] - p0[1]
        tol_x = max(15.0, 0.20 * abs(ex_dx))
        tol_y = max(15.0, 0.20 * abs(ex_dy))
        chk.check(abs(got_dx - ex_dx) <= tol_x and
                  abs(got_dy - ex_dy) <= tol_y,
                  f"camera cycle {c+1}: touchpad pointer follows expected delta",
                  f"got=({got_dx:.1f},{got_dy:.1f}) want=({ex_dx:.1f},{ex_dy:.1f}) from={p0}")
        if sess.backend == "x11" and not sess.native:
            shm = sess.read_cursor_shm()
            if shm:
                d = math.hypot(shm[0] - p_touch[0], shm[1] - p_touch[1])
                chk.check(d <= 12.0,
                          f"camera cycle {c+1}: touch cursor shm matches pointer",
                          f"shm=({shm[0]:.1f},{shm[1]:.1f}) pointer=({p_touch[0]:.1f},{p_touch[1]:.1f}) d={d:.1f}")
            check_probe_cursor_visible(
                chk, sess, p_touch, bg, W, H,
                f"camera cycle {c+1}: cursor visible after touch")

        # External mouse must also continue from the same pointer position.
        mark = sess.mark()
        sess.send_mouse([f"move {12 * sign:g} {6 * sign:g}", "nap 20",
                         f"move {6 * sign:g} 0"], extra_wait=0.12)
        mouse_lines, _, _ = sess.wait_since(mark, quiet=0.10, timeout=1.0)
        mev = parse_probe_events(mouse_lines)
        mms = [e for e in mev if e["kind"] == "MOTION" and
               e["f"].get("mode", "gui") == "gui"]
        chk.check(len(mms) >= 1,
                  f"camera cycle {c+1}: external mouse motion after return",
                  f"count={len(mms)}")
        if mms:
            p_mouse = (float(mms[-1]["f"]["x"]), float(mms[-1]["f"]["y"]))
            moved = math.hypot(p_mouse[0] - p_touch[0],
                               p_mouse[1] - p_touch[1])
            chk.check(moved >= 4.0,
                      f"camera cycle {c+1}: external mouse moves pointer",
                      f"moved={moved:.1f} from {p_touch} to {p_mouse}")
            if sess.backend == "x11" and not sess.native:
                shm2 = sess.read_cursor_shm()
                if shm2:
                    d2 = math.hypot(shm2[0] - p_mouse[0],
                                    shm2[1] - p_mouse[1])
                    chk.check(d2 <= 12.0,
                              f"camera cycle {c+1}: mouse cursor shm matches pointer",
                              f"shm=({shm2[0]:.1f},{shm2[1]:.1f}) pointer=({p_mouse[0]:.1f},{p_mouse[1]:.1f}) d={d2:.1f}")

    if sess.native and sess.backend == "x11":
        # The probe warps again 1.1 s after showing its confined menu cursor.
        # Wait past the idle timeout and move with the mouse first, without
        # a touch probe to repair a stale aperture.
        time.sleep(3.5)
        for axis, dx, dy in (("x", 7, 0), ("y", 0, -7), ("x", -7, 0)):
            mark = sess.mark()
            sess.send_mouse([f"move {dx} {dy}", "nap 18"] * 12)
            lines, _, _ = sess.wait_since(mark, quiet=0.1)
            moves = [e["f"] for e in parse_probe_events(lines)
                     if e["kind"] == "MOTION" and e["f"].get("mode") == "gui"]
            coords = [float(m[axis]) for m in moves]
            delta = coords[-1] - coords[0] if coords else 0
            chk.check(delta * (1 if dx + dy > 0 else -1) > 30,
                      f"camera idle: confined GUI follows mouse {dx},{dy}",
                      f"{axis}={coords}")
            if moves:
                point = (float(moves[-1]["x"]), float(moves[-1]["y"]))
                chk.check(compositor_cursor_visible(sess, point),
                          f"camera idle: visible cursor follows {dx},{dy}",
                          f"pointer={point}")


def parse_ready(line):
    m = re.search(r"READY (\d+)x(\d+) button=(-?\d+),(-?\d+) (\d+)x(\d+) hover=(\d+)", line)
    if not m:
        raise RegressionFailure(f"bad READY line: {line}")
    return {
        "w": int(m.group(1)), "h": int(m.group(2)),
        "bx": int(m.group(3)), "by": int(m.group(4)),
        "bw": int(m.group(5)), "bh": int(m.group(6)),
        "hover": int(m.group(7)),
    }


def sway_window_info(sess, title):
    env = sess.base_env()
    out = subprocess.check_output(["swaymsg", "-t", "get_tree", "-r"],
                                  env=env, text=True, timeout=5)
    root = json.loads(out)
    found = {"rect": None, "focused": False}

    def walk(n):
        if n.get("name") == title:
            found["rect"] = n.get("rect")
            found["focused"] = bool(n.get("focused"))
        for c in n.get("nodes", []) + n.get("floating_nodes", []):
            walk(c)

    walk(root)
    out = subprocess.check_output(["swaymsg", "-t", "get_outputs", "-r"],
                                  env=env, text=True, timeout=5)
    outputs = json.loads(out)
    screen = None
    for o in outputs:
        if o.get("active"):
            screen = (int(o["rect"]["width"]), int(o["rect"]["height"]))
            break
    return found["rect"], found["focused"], screen


def find_cursor_blobs(rgb, w, h, screen_w, screen_h):
    """Count cursor-arrow blobs on the light/flat test background.

    The system cursor's opaque dark arrow body is ~7x15 logical pixels.  Other
    dark UI at that scale is filtered by the arrow's narrow/tall component
    aspect, except the top Sway bar which is excluded.  Screenshots are
    captured at logical scale by grim -s 1.
    """
    if screen_w and screen_h:
        scale_x = w / float(screen_w)
        scale_y = h / float(screen_h)
        scale = min(scale_x, scale_y)
    else:
        scale = 1.0
    min_w = max(4, int(4 * scale))
    max_w = int(14 * scale) + 1
    min_h = max(9, int(10 * scale))
    max_h = int(24 * scale) + 1
    min_area = max(20, int(25 * scale * scale))
    max_area = int(300 * scale * scale) + 10
    top_ignore = int(30 * scale)
    seen = bytearray(w * h)
    blobs = []
    for y in range(top_ignore, h):
        row = y * w
        for x in range(w):
            idx = row + x
            if seen[idx]:
                continue
            o = idx * 3
            r, g, b = rgb[o], rgb[o + 1], rgb[o + 2]
            if not (r < 70 and g < 70 and b < 70):
                continue
            seen[idx] = 1
            q = [idx]
            xs = []
            ys = []
            while q:
                cur = q.pop()
                cy, cx = divmod(cur, w)
                xs.append(cx)
                ys.append(cy)
                for dy in (-1, 0, 1):
                    ny = cy + dy
                    if ny < top_ignore or ny >= h:
                        continue
                    nrow = ny * w
                    for dx in (-1, 0, 1):
                        nx = cx + dx
                        if nx < 0 or nx >= w:
                            continue
                        ni = nrow + nx
                        if seen[ni]:
                            continue
                        no = ni * 3
                        nr, ng, nb = rgb[no], rgb[no + 1], rgb[no + 2]
                        if nr < 70 and ng < 70 and nb < 70:
                            seen[ni] = 1
                            q.append(ni)
            x0, x1 = min(xs), max(xs)
            y0, y1 = min(ys), max(ys)
            bw = x1 - x0 + 1
            bh = y1 - y0 + 1
            area = len(xs)
            if (min_w <= bw <= max_w and min_h <= bh <= max_h and
                    min_area <= area <= max_area and bh >= bw + max(2, int(4 * scale))):
                blobs.append((x0, y0, x1, y1, area))
    return blobs


def test_touch_cursor(chk, sess):
    """Mode 2 touch + external-mouse cursor visibility regressions.

    Repro: touch-tap an X11/XWayland GUI window, shake the external mouse ->
    the effective cursor must reappear over the XWayland window.  Then
    touch-tap the Sway desktop and do not move the mouse -> the cursor must
    stay hidden with no leftover host-seat ghost cursor.  Moving the mouse
    afterwards restores exactly one visible cursor.
    """
    rect, focused, screen = sway_window_info(sess, "hover_probe_x11")
    chk.check(rect is not None and screen is not None,
              "touch-cursor: controlled floating X11 probe found")
    if rect is None or screen is None:
        return
    sw, sh = screen
    chk.check(rect["width"] < sw * 0.9 and rect["height"] < sh * 0.9,
              "touch-cursor: probe is floating with wallpaper visible",
              f"rect={rect} screen={sw}x{sh}")

    def blobs(label):
        w, h, rgb = sess.capture_screen(label=label, include_cursor=True, scale=1)
        found = find_cursor_blobs(rgb, w, h, sw, sh)
        print(f"  {label}: cursor blobs={found}")
        return found

    # Touch-tap the floating X11 probe away from the initial hole center.
    tx = rect["x"] + rect["width"] * 0.56
    ty = rect["y"] + rect["height"] * 0.60
    sess.send_touch([f"down 0 {tx / sw:.6f} {ty / sh:.6f}",
                     "nap 40", "up 0"], extra_wait=0.35)
    chk.check(bool(sway_window_info(sess, "hover_probe_x11")[1]),
              "touch-cursor: touch tap focuses X11 probe")

    # Shake external mouse: cursor must become visible over the XWayland win.
    for _ in range(4):
        sess.send_mouse(["move 30 10", "nap 20", "move -30 -10", "nap 20"],
                        extra_wait=0.05)
    time.sleep(0.15)
    shake_blobs = blobs("touch-cursor-after-steam-shake")
    chk.check(len(shake_blobs) == 1,
              "touch-cursor: external mouse reveals one cursor over XWayland",
              f"blobs={shake_blobs}")
    if shake_blobs:
        bx = (shake_blobs[0][0] + shake_blobs[0][2]) * 0.5
        by = (shake_blobs[0][1] + shake_blobs[0][3]) * 0.5
        chk.check(abs(bx - tx) <= 120.0 and abs(by - ty) <= 120.0,
                  "touch-cursor: revealed cursor is near the touch point",
                  f"cursor=({bx:.1f},{by:.1f}) touch=({tx:.1f},{ty:.1f})")

    # Touch-tap the Sway desktop outside the probe window; do NOT move mouse.
    dx, dy = 250.0, 300.0
    if not (rect["x"] > dx + 40 or rect["x"] + rect["width"] < dx - 40 or
            rect["y"] > dy + 40 or rect["y"] + rect["height"] < dy - 40):
        dx, dy = 120.0, 300.0
    sess.send_touch([f"down 0 {dx / sw:.6f} {dy / sh:.6f}",
                     "nap 40", "up 0"], extra_wait=0.35)
    chk.check(not sway_window_info(sess, "hover_probe_x11")[1],
              "touch-cursor: touch tap clears X11 focus to Sway desktop")
    desktop_blobs = blobs("touch-cursor-after-desktop-tap")
    chk.check(len(desktop_blobs) == 0,
              "touch-cursor: desktop tap hides cursor with no ghost cursor",
              f"blobs={desktop_blobs}")

    # Moving the external mouse must restore exactly one effective cursor.
    sess.send_mouse(["move 25 8", "nap 25"], extra_wait=0.25)
    wake_blobs = blobs("touch-cursor-after-desktop-mouse")
    chk.check(len(wake_blobs) == 1,
              "touch-cursor: mouse motion restores a single cursor",
              f"blobs={wake_blobs}")
    if wake_blobs:
        bx = (wake_blobs[0][0] + wake_blobs[0][2]) * 0.5
        by = (wake_blobs[0][1] + wake_blobs[0][3]) * 0.5
        chk.check(abs(bx - dx) <= 120.0 and abs(by - dy) <= 120.0,
                  "touch-cursor: restored cursor is near desktop touch point",
                  f"cursor=({bx:.1f},{by:.1f}) touch=({dx:.1f},{dy:.1f})")


def compositor_cursor_visible(sess, point):
    # XFixesGetCursorImage returns the arrow even when XWayland hides it.
    # Both --flat and --camera-auto paint solid 0x18a078. Use one frame so
    # the comparison never depends on a previous screencopy's cursor state.
    x, y = (max(0, round(v) - 12) for v in point)
    cmd = ["grim", "-c", "-s", "1", "-g", f"{x},{y} 48x48", "-t", "ppm", "-"]
    ppm = subprocess.check_output(cmd, env=sess.base_env(), timeout=10)
    rgb = ppm.split(b"\n", 3)[3]
    bg = (24, 160, 120)
    changed = sum(any(abs(rgb[i+k] - bg[k]) > 25 for k in range(3))
                  for i in range(0, len(rgb), 3))
    print(f"  compositor cursor at {point}: {changed} non-background pixels")
    (sess.dir / f"cursor-{x}-{y}-{time.monotonic_ns()}.ppm").write_bytes(ppm)
    return 40 <= changed < len(rgb) // 6


def idle_over_transient_window(chk, sess):
    """Close a Steam-like temporary X11 window while the cursor is hidden."""
    log = sess.dir / "transient.log"
    with log.open("wb") as out, subprocess.Popen(
            [str(sess.root / "hover_probe_x11"), "--flat", "--motion"],
            env=sess.base_env(), stdout=out) as win:
        try:
            deadline = time.monotonic() + 3
            # XWayland can send READY before the fullscreen transition
            # finishes. Wait for actual input on the temporary surface.
            moves = []
            while time.monotonic() < deadline and not moves:
                if "READY " not in log.read_text():
                    time.sleep(0.05)
                    continue
                mark = len(log.read_text().splitlines())
                sess.send_mouse(["move 5 0", "nap 30", "move -5 0"])
                _, events, _ = parse_event_lines_since(log, mark)
                moves = motions(events)
            chk.check(bool(moves), "focus-switch temporary X11 window receives motion")
            if not moves:
                return
            point = moves[-1][:2]
            chk.check(compositor_cursor_visible(sess, point),
                      "focus-switch cursor visible over temporary window")
            time.sleep(3.4)  # default cursor idle timeout is 3 seconds
            chk.check(not compositor_cursor_visible(sess, point),
                      "focus-switch cursor hidden before temporary window closes")
        finally:
            win.terminate()
    time.sleep(0.2)


def test_focus_switch(chk, sess):
    """External mouse crossing from an XWayland window onto the overlay.

    Regression: the overlay used to query XQueryPointer on every native
    relative mouse move whenever X11 held input focus.  Once the physical
    pointer left the X11 window, XWayland's X pointer froze while focus
    remained on the window; the pass-through aperture was then anchored to
    that stale X position and drifted away from the actual cursor.  Both
    seats then showed the white overlay cursor and clicks were swallowed.
    """
    rect, focused, screen = sway_window_info(sess, "hover_probe_x11")
    chk.check(rect is not None, "focus-switch floating X11 window found")
    if rect is None or screen is None:
        return
    sw, sh = screen
    chk.check(rect["width"] < sw * 0.9 and rect["height"] < sh * 0.9,
              "focus-switch probe is floating (not fullscreen)",
              f"rect={rect} screen={sw}x{sh}")
    idle_over_transient_window(chk, sess)
    # A tiny wiggle reports the current root pointer coordinate without
    # leaving the floating window.
    mark = sess.mark()
    sess.send_mouse(["move 3 0", "nap 20", "move -3 0", "nap 20"],
                    extra_wait=0.25)
    lines, ev, mark = sess.wait_since(mark)
    ms = motions(ev)
    chk.check(len(ms) >= 1, "focus-switch external mouse reaches X11 window",
              f"motions={len(ms)} rect={rect}")
    if not ms:
        return
    p0 = (ms[-1][0], ms[-1][1])
    # Step out of the X11 window across its nearest horizontal edge, then
    # come back to the exact same point.  Multiple relative moves outside
    # make the old stale-XQueryPointer aperture diverge permanently.
    if rect["x"] >= 100:
        target_x = max(20, rect["x"] - 70)
    else:
        target_x = min(sw - 20, rect["x"] + rect["width"] + 70)
    dx_total = int(round(target_x - p0[0]))
    steps = 12
    marks = [int(round(dx_total * i / steps)) for i in range(steps + 1)]
    out_lines = []
    for i in range(1, steps + 1):
        out_lines += [f"move {marks[i] - marks[i - 1]} 0", "nap 15"]
    out_mark = sess.mark()
    sess.send_mouse(out_lines, extra_wait=0.22)
    _, out_ev, _ = sess.wait_since(out_mark)
    chk.check(any(e["kind"] == "LEAVE" for e in out_ev),
              "focus-switch pointer leaves X11 window onto overlay",
              f"events={[e['kind'] for e in out_ev]}")
    # Return along the same relative path, then click in the window.  Sway's
    # pointer acceleration makes the exact return coordinate drift, so verify
    # that motion/click come back to the X11 window at the reported position.
    back_lines = []
    for i in range(steps, 0, -1):
        back_lines += [f"move {-(marks[i] - marks[i - 1])} 0", "nap 15"]
    mark = sess.mark()
    sess.send_mouse(back_lines + ["nap 40", "click left 60"], extra_wait=0.30)
    lines, ev, mark = sess.wait_since(mark)
    ms_back = motions(ev)
    chk.check(len(ms_back) >= 1,
              "focus-switch external mouse motion returns to X11 window",
              f"motions={len(ms_back)} p0={p0} lines={lines[:8]}")
    p_ret = (ms_back[-1][0], ms_back[-1][1]) if ms_back else p0
    chk.check(compositor_cursor_visible(sess, p_ret),
              "focus-switch cursor visible on X11 re-entry", f"pointer={p_ret}")
    downs, _ = click_pair(chk, ev, 0x110,
                          "focus-switch external mouse click after crossing overlay",
                          expect_x=p_ret[0], expect_y=p_ret[1], tol=25.0)
    if downs:
        bx, by = downs[0][2], downs[0][3]
        inside = (rect["x"] <= bx <= rect["x"] + rect["width"] and
                  rect["y"] <= by <= rect["y"] + rect["height"])
        chk.check(inside, "focus-switch click lands inside X11 window",
                  f"click=({bx:.1f},{by:.1f}) rect={rect}")


def run_case(chk, root, mode, backend, scenario, lock=False, verbose=False,
             compositor="nested", camera_cycles=3):
    label = f"[{scenario} {mode}/{backend}]"
    print(f"\n=== {label} ===")
    sess = None
    try:
        sess = Session(root, mode, backend, lock=lock, verbose=verbose,
                       camera=(scenario in ("camera", "camera-cycles",
                                            "camera-gestures")),
                       camera_cycles=(camera_cycles
                                      if scenario == "camera-cycles" else 0),
                       camera_ms=(12000 if scenario == "camera-gestures" else 0),
                       grab_gui=(scenario == "grab" or
                                 (scenario == "camera-cycles" and
                                  compositor == "native" and backend == "x11")),
                       compositor=compositor,
                       floating=(scenario in ("focus-switch", "touch-cursor")),
                       flat=(scenario in ("focus-switch", "touch-cursor")))
        if scenario == "camera":
            test_camera_gui(chk, sess)
        elif scenario == "camera-gestures":
            test_camera_gestures(chk, sess)
        elif scenario == "camera-cycles":
            print(f"  camera-cycles iterations: {camera_cycles}")
            test_camera_cycles(chk, sess, cycles=camera_cycles)
        elif scenario == "grab" and not sess.native:
            info = parse_ready(sess.ready_line)
            sess.width, sess.height = info["w"], info["h"]
            test_mode2_grab(chk, sess)
        elif scenario == "focus-switch":
            info = parse_ready(sess.ready_line)
            sess.width, sess.height = info["w"], info["h"]
            test_focus_switch(chk, sess)
        elif scenario == "touch-cursor":
            info = parse_ready(sess.ready_line)
            sess.width, sess.height = info["w"], info["h"]
            test_touch_cursor(chk, sess)
        else:
            info = parse_ready(sess.ready_line)
            sess.width, sess.height = info["w"], info["h"]
            if sess.native and backend == "x11":
                try:
                    _r, _f, scr = sway_window_info(sess, "hover_probe_x11")
                    if scr:
                        sess.width, sess.height = scr
                except Exception:
                    pass
            print(f"  probe {sess.width}x{sess.height} button={info['bx']},{info['by']} {info['bw']}x{info['bh']}")
            if scenario == "lock":
                test_lock_relative(chk, sess)
            elif scenario == "mode1":
                test_mode1(chk, sess)
                test_concurrency(chk, sess, label)
            elif scenario in ("mode2", "grab"):
                test_mode2(chk, sess)
            elif scenario == "mode3":
                test_mode3(chk, sess)
    except Exception as e:
        chk.check(False, f"{label}: session/scenario exception", repr(e))
        if sess:
            print(sess.tail_logs())
    finally:
        if sess:
            sess.cleanup()
            # Keep logs for failed runs only; remove passing session dirs.
            if chk.failed == 0 and not verbose:
                shutil.rmtree(sess.dir, ignore_errors=True)
            else:
                print(f"  logs: {sess.dir}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default=str(Path(__file__).resolve().parent.parent))
    ap.add_argument("--only", default="", help="substring filter for case labels")
    ap.add_argument("--verbose", action="store_true")
    ap.add_argument("--no-x11", action="store_true")
    ap.add_argument("--compositor", choices=["auto", "nested", "native"],
                    default="auto")
    ap.add_argument("--camera-cycles", type=int, default=3,
                    help="camera-cycles iteration count (default 3; use e.g. 20 for ~1 minute)")
    args = ap.parse_args()
    root = Path(args.root).resolve()
    if not (root / "touch2key").exists():
        print(f"touch2key binary not found in {root}; build first", file=sys.stderr)
        return 2
    cases = [
        ("mode1", "touchpad", "wayland", False),
        ("mode1", "touchpad", "x11", False),
        ("mode2", "touchscreen", "wayland", False),
        ("mode2", "touchscreen", "x11", False),
        ("mode3", "touchscreen_blocked", "wayland", False),
        ("mode3", "touchscreen_blocked", "x11", False),
        ("camera", "touchpad", "wayland", False),
        ("camera", "touchpad", "x11", False),
        ("camera", "touchscreen", "x11", False),
        ("camera-gestures", "touchscreen", "x11", False),
        ("camera-gestures", "touchpad", "x11", False),
        ("camera-gestures", "touchpad", "wayland", False),
        ("camera-cycles", "touchpad", "wayland", False),
        ("camera-cycles", "touchpad", "x11", False),
        ("grab", "touchscreen", "x11", False),
        ("focus-switch", "touchpad", "x11", False),
        ("touch-cursor", "touchscreen", "x11", False),
        ("lock", "touchscreen", "wayland", True),
    ]
    if args.no_x11 or not (root / "hover_probe_x11").exists():
        cases = [c for c in cases if c[2] != "x11"]
    compositor = args.compositor
    if compositor == "auto":
        compositor = "native" if os.environ.get("SWAYSOCK") else "nested"
    # Native grabs exercise the full direct-touch path, including
    # the first external mouse click after releasing a confined drag.
    if compositor != "native":
        # focus-switch/touch-cursor target the native layer-shell
        # compositor-cursor path.
        cases = [c for c in cases
                 if c[0] not in ("focus-switch", "touch-cursor")]
    chk = Checker()
    for scenario, mode, backend, lock in cases:
        label = f"[{scenario} {mode}/{backend}]"
        if args.only and args.only not in label:
            continue
        run_case(chk, root, mode, backend, scenario, lock=lock,
                 verbose=args.verbose, compositor=compositor,
                 camera_cycles=args.camera_cycles)
    print(f"\nRESULT: {'PASS' if chk.failed == 0 else 'FAIL'} ({chk.passed} passed, {chk.failed} failed)")
    if chk.failed:
        for f in chk.failures:
            print("  -", f)
    return 0 if chk.failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
