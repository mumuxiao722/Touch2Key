# SPDX-License-Identifier: GPL-3.0-only
"""Session controls and management of validated layout copies."""
import json
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import uuid
import os
from pathlib import Path

from gi.repository import Gdk, Gio, GLib, Gsk, Gtk, Pango

try:
    from .i18n import (tr, trf, available_locales, get_language_preference,
                       save_language_preference, set_language, get_language,
                       add_language_listener, LANGUAGE_NAMES)
except ImportError:
    from i18n import (tr, trf, available_locales, get_language_preference,
                      save_language_preference, set_language, get_language,
                      add_language_listener, LANGUAGE_NAMES)


MODES = []


def refresh_translations() -> None:
    MODES[:] = [("touchpad", tr('触控板')), ("touchscreen", tr('直接点击')),
                ("touchscreen_blocked", tr('仅按键'))]


refresh_translations()
add_language_listener(refresh_translations)


def layout_name(layout, path):
    name = layout.get("name")
    if isinstance(name, str) and name.strip():
        return " ".join(name.split())
    stem = Path(path).stem
    try:
        uuid.UUID(stem)
    except ValueError:
        if stem not in ("layout", "default") and not re.fullmatch(r"[0-9a-fA-F]{16,}", stem):
            return stem
    return tr('未命名布局')


def layout_folder():
    return Path(os.environ.get("XDG_CONFIG_HOME") or Path.home() / ".config") / "touch2key" / "layouts"


def template_folders():
    folders = {Path(__file__).resolve().parent.parent / "layouts"}
    if os.getenv("T2K_DEFAULT_TEMPLATE"):
        folders.add(Path(os.environ["T2K_DEFAULT_TEMPLATE"]).resolve().parent)
    return folders


def template_copy(path):
    # Match t2k_template_target() even when source and installed paths differ.
    value = 14695981039346656037
    for byte in os.fsencode(path.name):
        value = ((value ^ byte) * 1099511628211) & 0xffffffffffffffff
    return layout_folder().parent / f"{value:016x}.json"


def exit_title():
    if "T2K_LAUNCHES_GAME" not in os.environ:
        return tr('退出 Touch2Key（若托管则同时结束游戏）')
    if os.environ.get("T2K_LAUNCHES_GAME") == "1":
        return tr('结束游戏并退出 Touch2Key')
    return tr('退出 Touch2Key')


class _NativeScale(Gtk.LayoutManager):
    """Lay out GTK in host logical units on labwc's native-pixel output."""

    def __init__(self, scale, native=False):
        super().__init__()
        self.scale = scale
        self.native = native

    def do_measure(self, widget, orientation, for_size):
        return 1, 1, -1, -1

    def do_allocate(self, widget, width, height, baseline):
        if width < 1 or height < 1:
            return
        if self.native:
            # The canvas spans the whole output. Invert only the editor UI
            # transform, including its rounding at fractional scale factors.
            root = widget.get_root()
            w, h = root.native_size
        else:
            widget.get_root().native_size = width, height
            w, h = max(1, round(width / self.scale)), max(1, round(height / self.scale))
        child = widget.get_first_child()
        child.allocate(w, h, -1, Gsk.Transform.new().scale(width / w, height / h))


def _wrap_scaled(content, scale, native=False):
    wrapper = Gtk.Box()
    wrapper.set_layout_manager(_NativeScale(scale, native))
    wrapper.append(content)
    return wrapper


def set_game_content(window, content):
    # The nested compositor maps its framebuffer to the outer logical size.
    # Native Wayland sessions already receive the GTK scale from their output.
    try:
        scale = float(os.environ.get("T2K_UI_SCALE", os.environ.get("T2K_CURSOR_SCALE", "1")))
    except ValueError:
        scale = 1
    if not 0.1 <= scale <= 16:
        scale = 1
    window.ui_scale = scale
    window.set_child(_wrap_scaled(content, scale) if scale != 1 else content)


def native_canvas(window, canvas):
    return _wrap_scaled(canvas, window.ui_scale, True) if window.ui_scale != 1 else canvas


# Native Sway: opening a normal toplevel steals keyboard focus from a
# fullscreen X11/GLFW game, which makes the game auto-iconify and hands focus
# to its launcher.  Run the in-game GTK UI as an XWayland override-redirect
# surface instead: Sway keeps the game as the active view while the unmanaged
# surface still receives pointer and keyboard input, so nothing minimizes.
def _sway_x11_enabled():
    return os.environ.get("T2K_EDITOR_SWAY_X11") == "1"


def _uses_sway_layer_shell():
    return bool(
        os.environ.get("SWAYSOCK") and
        not os.environ.get("T2K_EDITOR_NESTED") and
        not _sway_x11_enabled()
    )


def _desktop_application_entries():
    """Return (name, app_id, shell_command) for launchable desktop apps."""
    home = os.environ.get("HOME", "")
    data_home = os.environ.get("XDG_DATA_HOME") or (
        os.path.join(home, ".local/share") if home else "")
    dirs = []
    if data_home:
        dirs.append(os.path.join(data_home, "applications"))
    data_dirs = os.environ.get("XDG_DATA_DIRS") or "/usr/local/share:/usr/share"
    for base in data_dirs.split(":"):
        if base:
            dirs.append(os.path.join(base, "applications"))
    seen = set()
    entries = []
    for folder in dirs:
        try:
            names = sorted(os.listdir(folder))
        except OSError:
            continue
        for name in names:
            if not name.endswith(".desktop") or name in seen:
                continue
            path = os.path.join(folder, name)
            info = {}
            in_main = False
            try:
                with open(path, encoding="utf-8", errors="replace") as stream:
                    for raw in stream:
                        line = raw.strip()
                        if not line or line.startswith("#"):
                            continue
                        if line.startswith("["):
                            in_main = line == "[Desktop Entry]"
                            continue
                        if not in_main or "=" not in line:
                            continue
                        key, value = line.split("=", 1)
                        if key in ("Type", "Name", "Exec", "TryExec", "Hidden", "NoDisplay"):
                            info.setdefault(key.strip(), value.strip())
            except OSError:
                continue
            if info.get("Type") != "Application":
                continue
            if info.get("Hidden", "").lower() == "true" or info.get("NoDisplay", "").lower() == "true":
                continue
            try_exec = info.get("TryExec", "")
            if try_exec and shutil.which(try_exec) is None:
                continue
            title = info.get("Name", "").strip()
            exec_line = info.get("Exec", "").strip()
            if not title or not exec_line:
                continue
            try:
                tokens = shlex.split(exec_line)
            except ValueError:
                continue
            argv = []
            for token in tokens:
                cleaned = re.sub(r"%[fFuUdDnNickvm]", "", token)
                cleaned = cleaned.replace("%%", "%")
                if cleaned:
                    argv.append(cleaned)
            if not argv:
                continue
            seen.add(name)
            entries.append((title, name[:-8], path, shlex.join(argv)))
    entries.sort(key=lambda item: (item[0].casefold(), item[1]))
    return entries


def _sway_x11_output_size():
    try:
        display = Gdk.Display.get_default()
        monitors = display.get_monitors() if display is not None else None
        if monitors is None:
            return 0, 0
        best_w = best_h = best_area = 0
        for i in range(monitors.get_n_items()):
            monitor = monitors.get_item(i)
            if monitor is None:
                continue
            geom = monitor.get_geometry()
            area = int(geom.width) * int(geom.height)
            if area > best_area:
                best_w, best_h, best_area = int(geom.width), int(geom.height), area
        return best_w, best_h
    except Exception:
        return 0, 0


def prepare_sway_x11_window(window):
    """Make an in-game GTK window an unmanaged X11 surface on native Sway."""
    if not _sway_x11_enabled():
        return False
    try:
        import ctypes
        from gi.repository import GdkX11  # noqa: F401
    except Exception:
        return False
    class XWMHints(ctypes.Structure):
        _fields_ = [
            ("flags", ctypes.c_long),
            ("input", ctypes.c_int),
            ("initial_state", ctypes.c_int),
            ("icon_pixmap", ctypes.c_ulong),
            ("icon_window", ctypes.c_ulong),
            ("icon_x", ctypes.c_int),
            ("icon_y", ctypes.c_int),
            ("icon_mask", ctypes.c_ulong),
            ("window_group", ctypes.c_ulong),
        ]
    class XSetWindowAttributes(ctypes.Structure):
        _fields_ = [
            ("background_pixmap", ctypes.c_ulong),
            ("background_pixel", ctypes.c_ulong),
            ("border_pixmap", ctypes.c_ulong),
            ("border_pixel", ctypes.c_ulong),
            ("bit_gravity", ctypes.c_int),
            ("win_gravity", ctypes.c_int),
            ("backing_store", ctypes.c_int),
            ("backing_planes", ctypes.c_ulong),
            ("backing_pixel", ctypes.c_ulong),
            ("save_under", ctypes.c_int),
            ("event_mask", ctypes.c_long),
            ("do_not_propagate_mask", ctypes.c_long),
            ("override_redirect", ctypes.c_int),
            ("colormap", ctypes.c_ulong),
            ("cursor", ctypes.c_ulong),
        ]
    try:
        lib = ctypes.CDLL("libX11.so.6")
    except Exception:
        return False
    lib.XOpenDisplay.argtypes = [ctypes.c_char_p]
    lib.XOpenDisplay.restype = ctypes.c_void_p
    lib.XChangeWindowAttributes.argtypes = [
        ctypes.c_void_p, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_void_p]
    lib.XSetWMHints.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_void_p]
    lib.XMoveResizeWindow.argtypes = [
        ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_int,
        ctypes.c_uint, ctypes.c_uint]
    lib.XRaiseWindow.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
    lib.XFlush.argtypes = [ctypes.c_void_p]
    dpy = lib.XOpenDisplay(None)
    if not dpy:
        return False
    width, height = _sway_x11_output_size()
    window.set_decorated(False)
    if width > 0 and height > 0:
        window.set_default_size(width, height)
    state = {"w": width, "h": height}

    def apply(*_args):
        surface = window.get_surface()
        if surface is None or not hasattr(surface, "get_xid"):
            return False
        try:
            xid = int(surface.get_xid())
        except Exception:
            return False
        attrs = XSetWindowAttributes()
        attrs.override_redirect = 1
        # CWOverrideRedirect = 1 << 9
        lib.XChangeWindowAttributes(dpy, xid, 512, ctypes.byref(attrs))
        hints = XWMHints()
        hints.flags = 1  # InputHint
        hints.input = 1
        lib.XSetWMHints(dpy, xid, ctypes.byref(hints))
        if state["w"] > 0 and state["h"] > 0:
            lib.XMoveResizeWindow(dpy, xid, 0, 0, state["w"], state["h"])
        lib.XRaiseWindow(dpy, xid)
        lib.XFlush(dpy)
        return False

    def on_realize(*_args):
        apply()
        GLib.idle_add(apply)
        return False

    def on_map(*_args):
        apply()
        GLib.timeout_add(40, apply)

    window.connect("realize", on_realize)
    window.connect("map", on_map)
    return True


_APP_CHOOSER_HELPER = r"""
import json, os, shutil, subprocess, sys
path = sys.argv[1]
try:
    with open(path, encoding="utf-8") as stream:
        apps = json.load(stream)
except Exception:
    apps = []
try:
    os.unlink(path)
except OSError:
    pass
if not apps:
    raise SystemExit(1)
labels = [app["label"] for app in apps]
by_label = {app["label"]: app for app in apps}
selected = None
def run_pick(argv, input_text=None):
    try:
        result = subprocess.run(
            argv,
            input=input_text,
            stdin=None if input_text is not None else subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
        )
    except OSError:
        return None
    if result.returncode != 0:
        return None
    text = result.stdout.strip()
    return text.splitlines()[0] if text else None
if shutil.which("zenity"):
    selected = run_pick(
        ["zenity", "--list", "--title=Touch2Key", "--column=Application",
         "--hide-header", "--width=520", "--height=600"] + labels)
elif shutil.which("yad"):
    selected = run_pick(
        ["yad", "--list", "--title=Touch2Key", "--column=Application",
         "--no-headers", "--width=520", "--height=600"] + labels)
elif shutil.which("kdialog"):
    argv = ["kdialog", "--title", "Touch2Key", "--menu", "Select application"]
    for app in apps:
        argv.extend([app["label"], app["label"]])
    selected = run_pick(argv)
else:
    text = "\n".join(labels) + "\n"
    for tool, argv in (
        ("rofi", ["rofi", "-dmenu", "-i", "-p", "Touch2Key"]),
        ("wofi", ["wofi", "--dmenu", "--prompt", "Touch2Key"]),
        ("fuzzel", ["fuzzel", "--dmenu", "--prompt", "Touch2Key"]),
    ):
        if shutil.which(tool):
            selected = run_pick(argv, text)
            break
if not selected:
    raise SystemExit(0)
app = by_label.get(selected)
if not app:
    for label in labels:
        if selected == label or selected.startswith(label):
            app = by_label[label]
            break
if not app:
    raise SystemExit(0)
env = os.environ.copy()
gio = shutil.which("gio")
if gio and app.get("path"):
    try:
        if subprocess.call([gio, "launch", app["path"]], env=env,
                           stdin=subprocess.DEVNULL,
                           stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL) == 0:
            raise SystemExit(0)
    except OSError:
        pass
for tool in ("gtk4-launch", "gtk-launch"):
    launcher = shutil.which(tool)
    if launcher and app.get("id"):
        try:
            if subprocess.call([launcher, app["id"]], env=env,
                               stdin=subprocess.DEVNULL,
                               stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL) == 0:
                raise SystemExit(0)
        except OSError:
            pass
if app.get("command"):
    subprocess.Popen(["/bin/sh", "-c", app["command"]], env=env,
                     stdin=subprocess.DEVNULL,
                     stdout=subprocess.DEVNULL,
                     stderr=subprocess.DEVNULL,
                     start_new_session=True)
"""


class QuickMenu(Gtk.ApplicationWindow):
    def __init__(self, app, fd, path, layout, edit, check_layout, title, copy_layout=None):
        super().__init__(application=app)
        self.fd = fd
        os.set_inheritable(fd, False)
        self.path = Path(path).absolute()
        self.layout = layout
        self.edit = edit
        self.check_layout = check_layout
        self.copy_layout = copy_layout
        self.exit_code = 2
        self.set_title(title)
        self.set_decorated(False)
        self.add_css_class("editor-window")
        self.add_css_class("in-game")
        self.add_css_class("quick-menu")
        root = Gtk.Overlay()
        set_game_content(self, root)
        shade = self.button("", self.dismiss)
        shade.add_css_class("menu-shade")
        shade.set_focusable(False)
        shade.set_hexpand(True)
        root.set_child(shade)
        self.panel = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=10)
        self.panel.add_css_class("menu-panel")
        # Bound the panel to the available logical width in portrait too.
        viewport = Gtk.ScrolledWindow(halign=Gtk.Align.END)
        viewport.set_policy(Gtk.PolicyType.AUTOMATIC, Gtk.PolicyType.NEVER)
        viewport.set_propagate_natural_width(True)
        self.viewport = viewport
        self.panel_width = 392
        self.available_width = 429
        self.panel.set_size_request(392, -1)
        size = Gtk.DrawingArea()
        size.connect("resize", self._fit_panel)
        shade.set_child(size)
        viewport.set_child(self.panel)
        root.add_overlay(viewport)
        keys = Gtk.EventControllerKey.new()
        keys.connect("key-pressed", self.key_pressed)
        self.add_controller(keys)
        self.home()
        pending = os.environ.pop("T2K_CONFIRM_DELETE", "")
        if os.environ.get("T2K_CONFIRM_EXIT") == "1":
            self.confirm_exit()
        elif pending:
            self.confirm_delete(Path(pending))
        self._focus_timeout = 0
        self._ever_focused = False
        self._panel_timer = GLib.timeout_add(120, self._update_panel_region)
        self.connect("realize", self._watch_focus)
        self.connect("map", self._check_focus)
        self.connect("unmap", self._cancel_focus_check)
        self._sway_x11_override = prepare_sway_x11_window(self)
        self._sway_overlay = bool(
            not self._sway_x11_override and os.environ.get("SWAYSOCK") and
            not os.environ.get("T2K_EDITOR_NESTED")
        )
        if not self._sway_overlay and not self._sway_x11_override:
            self.fullscreen()
        self.present()
        if self._sway_overlay:
            # Sway xdg-fullscreen views get an opaque black backdrop; keep the
            # quick menu as a floating full-output window so transparency works.
            GLib.idle_add(self._ensure_sway_overlay)
            for delay in (80, 220, 500):
                GLib.timeout_add(delay, self._ensure_sway_overlay)
        elif not self._sway_x11_override:
            self.fullscreen()

    def _update_panel_region(self):
        if not self.get_mapped():
            return True
        path = os.environ.get("T2K_PANEL_FILE", "")
        if not path:
            return True
        try:
            result = self.viewport.compute_bounds(self)
            if isinstance(result, tuple):
                ok, rect = result
            else:
                ok, rect = False, None
            if not ok or rect is None:
                return True
            scale = float(getattr(self, "ui_scale", 1.0) or 1.0)
            x0 = int(round(rect.get_x() * scale))
            y0 = int(round(rect.get_y() * scale))
            x1 = int(round((rect.get_x() + rect.get_width()) * scale))
            y1 = int(round((rect.get_y() + rect.get_height()) * scale))
            if x1 <= x0 or y1 <= y0:
                return True
            tmp = path + ".tmp"
            with open(tmp, "w", encoding="utf-8") as stream:
                stream.write(f"{x0} {y0} {x1} {y1}\n")
            os.replace(tmp, path)
        except Exception:
            pass
        return True

    def _ensure_sway_overlay(self):
        if not getattr(self, "_sway_overlay", False):
            return False
        try:
            tree = json.loads(subprocess.check_output(
                ["swaymsg", "-t", "get_tree"], timeout=2,
                stderr=subprocess.DEVNULL,
            ))
            outputs = json.loads(subprocess.check_output(
                ["swaymsg", "-t", "get_outputs"], timeout=2,
                stderr=subprocess.DEVNULL,
            ))
        except Exception:
            return False
        pid = os.getpid()
        node_id = None

        def find(node):
            nonlocal node_id
            if node_id is not None or not isinstance(node, dict):
                return
            if node.get("pid") == pid and node.get("type") in ("con", "floating_con"):
                node_id = node.get("id")
                return
            for child in node.get("nodes") or []:
                find(child)
            for child in node.get("floating_nodes") or []:
                find(child)

        find(tree)
        if not node_id or not isinstance(outputs, list) or not outputs:
            return False
        out = next((o for o in outputs if o.get("focused")), outputs[0])
        rect = out.get("rect") if isinstance(out, dict) else None
        if not isinstance(rect, dict):
            return False
        width = int(rect.get("width") or 0)
        height = int(rect.get("height") or 0)
        x = int(rect.get("x") or 0)
        y = int(rect.get("y") or 0)
        if width <= 0 or height <= 0:
            return False
        cmd = (
            f"[con_id={int(node_id)}] floating enable, "
            f"move absolute position {x} {y}, "
            f"resize set width {width} height {height}"
        )
        try:
            subprocess.run(
                ["swaymsg", cmd], timeout=2,
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                check=False,
            )
        except Exception:
            return False
        return False

    def _fit_panel(self, _area, width, _height):
        # Leave room for the CSS padding and border on narrow portrait outputs.
        self.available_width = width
        self.panel.set_size_request(max(1, min(self.panel_width, width - 37)), -1)

    def _watch_focus(self, _window):
        # Keyboard focus (Gtk.Window.is_active) can be absent on touch-only seats.
        self.get_surface().connect("notify::state", self._check_focus)

    def _focused(self):
        return bool(self.get_surface().get_state() & Gdk.ToplevelState.FOCUSED)

    def _cancel_focus_check(self, *_args):
        if self._focus_timeout:
            GLib.source_remove(self._focus_timeout)
            self._focus_timeout = 0

    def _check_focus(self, *_args):
        # A launcher can replace its login window while the menu is open.
        # The session suspends the overlay until this menu returns.
        if not self.get_mapped():
            return
        if self._focused():
            self._ever_focused = True
            self._cancel_focus_check()
        elif not self._focus_timeout:
            # Allow initial activation and brief compositor focus changes.
            delay = 350 if self._ever_focused else 1500
            self._focus_timeout = GLib.timeout_add(delay, self._close_if_hidden)

    def _close_if_hidden(self):
        self._focus_timeout = 0
        if self.get_mapped() and not self._focused():
            # Only close this menu. The layout editor may share the application.
            self.close()
        return GLib.SOURCE_REMOVE

    @staticmethod
    def button(label, callback, style=None):
        button = Gtk.Button(label=label)
        if style:
            button.add_css_class(style)
        button.connect("clicked", lambda _b: callback())
        return button

    def dismiss(self):
        self.get_application().quit()

    def key_pressed(self, _keys, key, _code, _mods):
        if key != Gdk.KEY_Escape:
            return False
        self.back()
        return True

    def _cancel_windows_timer(self):
        timer = getattr(self, "_windows_timer", 0)
        if timer:
            GLib.source_remove(timer)
            self._windows_timer = 0

    def page(self, title, back, *, width=392):
        self._cancel_windows_timer()
        self.back = back
        self.panel_width = width
        self.viewport.set_max_content_width(width + 37)
        self._fit_panel(None, self.available_width, 0)
        while self.panel.get_first_child():
            self.panel.remove(self.panel.get_first_child())
        header = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        heading = Gtk.Label(label=title, xalign=0, hexpand=True)
        heading.add_css_class("menu-heading")
        header.append(heading)
        header.append(self.button(tr('返回游戏') if back == self.dismiss else tr('返回'), back))
        self.panel.append(header)
        scroll = Gtk.ScrolledWindow(vexpand=True)
        scroll.set_policy(Gtk.PolicyType.NEVER, Gtk.PolicyType.AUTOMATIC)
        self.body = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=9)
        scroll.set_child(self.body)
        self.scroll = scroll
        self.panel.append(scroll)
        self.error = Gtk.Label(xalign=0, wrap=True, max_width_chars=36)
        self.error.add_css_class("error-label")
        self.error.set_visible(False)
        self.panel.append(self.error)

    def message(self, message):
        self.error.set_text(message[:240])
        self.error.set_visible(True)

    def note(self, text):
        label = Gtk.Label(label=text, xalign=0, wrap=True, max_width_chars=32)
        label.set_wrap_mode(Pango.WrapMode.WORD_CHAR)
        label.add_css_class("menu-note")
        self.body.append(label)

    def send(self, command):
        if self.exit_code == 3:
            return
        payload = os.fsencode(command)
        try:
            if os.write(self.fd, payload) != len(payload):
                raise OSError(tr('菜单请求未完整发送'))
        except OSError as exc:
            self.message(str(exc))
            return
        self.exit_code = 3
        self.dismiss()

    def home(self):
        self.page("Touch2Key", self.dismiss)
        scene = tr('相机') if os.environ.get("T2K_LIVE_SCENE") == "camera" else "GUI"
        self.note(trf('当前布局  ·  {0}    /    {1}', layout_name(self.layout, self.path), scene))
        self.body.append(self.button(tr('切换布局'), self.layouts))
        if not _uses_sway_layer_shell():
            self.body.append(self.button(tr('窗口切换'), self.windows))
            self.body.append(self.button(tr('打开窗口'), self.open_window))
        self.note(tr('触摸模式  ·  自动保存到当前布局'))
        current = os.environ.get("T2K_LIVE_MODE") or self.layout.get("touch_mode", "touchpad")
        modes = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=4, homogeneous=True)
        for mode, title in MODES:
            modes.append(self.button(title, lambda m=mode: self.send("mode " + m),
                                     "suggested-action" if mode == current else None))
        self.body.append(modes)
        self.note(tr('模式 3 屏蔽按键外的触摸，外接鼠标仍可用。切换布局时会恢复该布局上次的模式。'))
        self.body.append(Gtk.Separator())
        if "T2K_SEND_KEYS" in os.environ:
            keys = self.button(tr('发送键值'), self.send_keys)
            keys.set_sensitive(os.environ["T2K_SEND_KEYS"] == "1")
            self.body.append(keys)
            if not keys.get_sensitive():
                self.note(tr('请先激活接收按键的窗口，再打开菜单。'))
        self.body.append(self.button(tr('控件编辑'), lambda: self.edit(False)))
        self.body.append(self.button(tr('布局编辑'), lambda: self.edit(True)))
        self.body.append(self.button(tr('界面语言'), self.languages))
        self.panel.append(self.button(exit_title(), self.confirm_exit, "danger-action"))
        error = os.environ.pop("T2K_MENU_ERROR", "")
        if error:
            self.message(error)

    def _windows_text(self):
        path = os.environ.get("T2K_WINDOWS_FILE", "")
        if path:
            try:
                with open(path, encoding="utf-8", errors="replace") as stream:
                    return stream.read()
            except OSError:
                pass
        return os.environ.get("T2K_WINDOWS", "")

    def _render_windows(self, raw):
        while self.body.get_first_child():
            self.body.remove(self.body.get_first_child())
        rows = []
        for line in raw.splitlines():
            parts = line.split("\t", 3)
            if len(parts) != 4:
                continue
            wid_s, flags_s, app, title = parts
            try:
                wid = int(wid_s)
                flags = int(flags_s)
            except ValueError:
                continue
            app = app.strip()
            title = title.strip()
            label = title or app or tr('未命名窗口')
            if app and app not in label:
                label = f"{label} [{app}]"
            tags = []
            if flags & 1:
                tags.append(tr('当前'))
            if flags & 2:
                tags.append(tr('已最小化'))
            if tags:
                label = f"{label}  ·  " + " / ".join(tags)
            rows.append((wid, label, flags))
        if not rows:
            self.note(tr('没有可切换的窗口'))
            return
        for wid, label, flags in rows:
            self.body.append(self.button(
                label, lambda w=wid: self.send(f"window {w}"),
                "suggested-action" if flags & 1 else None,
            ))

    def windows(self):
        self.page(tr('窗口切换'), self.home)
        self.note(tr('选择要切换的窗口'))
        self._windows_raw = None

        def refresh():
            if not self.get_mapped():
                return False
            raw = self._windows_text()
            if raw != self._windows_raw:
                self._windows_raw = raw
                self._render_windows(raw)
            return True

        refresh()
        self._windows_timer = GLib.timeout_add(250, refresh)

    def open_window(self):
        entries = _desktop_application_entries()
        if not entries:
            self.message(tr('没有可打开的应用'))
            return
        items = []
        used = set()
        for title, app_id, path, command in entries[:200]:
            label = title
            if label in used:
                label = f"{title} [{app_id}]"
            while label in used:
                label += " "
            used.add(label)
            items.append({"label": label, "id": app_id,
                          "path": path, "command": command})
        fd = -1
        applist = ""
        try:
            fd, applist = tempfile.mkstemp(prefix="touch2key-apps-",
                                           suffix=".json")
            with os.fdopen(fd, "w", encoding="utf-8") as stream:
                json.dump(items, stream, ensure_ascii=False)
            fd = -1
        except OSError as exc:
            if fd >= 0:
                os.close(fd)
            self.message(str(exc))
            return
        try:
            subprocess.Popen(
                [sys.executable, "-c", _APP_CHOOSER_HELPER, applist],
                cwd=os.path.expanduser("~"),
                env=os.environ.copy(),
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                start_new_session=True,
            )
        except OSError as exc:
            try:
                os.unlink(applist)
            except OSError:
                pass
            self.message(str(exc))
            return
        self.dismiss()

    def languages(self, notice=None):
        self.page(tr('界面语言'), self.home)
        if notice:
            self.note(notice)
        current = get_language_preference()

        def apply_language(code):
            set_language()
            self.set_title(tr('Touch2Key 菜单'))
            name = LANGUAGE_NAMES.get(get_language(), get_language())
            self.languages(trf('界面语言已切换为 {0}', name))
            return GLib.SOURCE_REMOVE

        def choose(code):
            try:
                save_language_preference(code)
            except (OSError, ValueError) as exc:
                self.message(str(exc))
                return
            # Rebuild the menu after the button signal has returned.
            GLib.idle_add(apply_language, code)

        for code in ["auto"] + available_locales():
            title = tr('跟随系统') if code == "auto" else LANGUAGE_NAMES.get(code, code)
            self.body.append(self.button(
                title, lambda c=code: choose(c),
                "suggested-action" if code == current else None,
            ))

    def send_keys(self):
        if __package__:
            from .panels import key_sender
        else:
            from panels import key_sender
        self.page(tr('发送键值'), self.home, width=790)
        self.body.append(key_sender(lambda semantic: self.send("keys " + semantic)))

    def layouts(self, replacing=False):
        self.page(tr('选择替代布局') if replacing else tr('切换布局'), self.home)
        if replacing:
            self.note(tr('先切换到其他布局，成功后再确认删除。切换失败时保留原布局。'))
        else:
            self.note(tr('当前布局'))
            self.layout_row(self.path, layout_name(self.layout, self.path), active=True)
            self.body.append(self.button(tr('重新加载当前布局'), lambda: self.choose(self.path)))
            self.body.append(self.button(tr('新建布局'), self.new_layout, "suggested-action"))
        user = layout_folder()
        templates = template_folders()
        seen = {self.path.resolve()}
        groups = [(tr('我的布局'), user), (tr('我的布局'), user.parent)]
        if self.path.resolve().parent not in templates:
            groups.append((tr('同目录'), self.path.parent))
        groups.extend((tr('内置布局'), folder) for folder in sorted(templates))
        for label, folder in groups:
            rows = []
            try:
                paths = sorted(folder.glob("*.json"))
            except OSError:
                continue
            for path in paths:
                try:
                    real = path.resolve()
                    if real in seen or not path.is_file() or path.stat().st_size > 16 * 1024 * 1024:
                        continue
                    # Probe metadata only. Validate the full file before any action.
                    with path.open(encoding="utf-8") as stream:
                        doc = json.load(stream)
                    if not isinstance(doc, dict) or not isinstance(doc.get("orientations"), dict):
                        continue
                    seen.add(real)
                    rows.append((layout_name(doc, path), path))
                except (OSError, ValueError, RuntimeError):
                    continue
            if rows:
                self.note(label)
                counts = {}
                for name, path in sorted(rows):
                    counts[name] = counts.get(name, 0) + 1
                    if counts[name] > 1:
                        name = f"{name}（{counts[name]}）"
                    self.layout_row(path, name, replacing=replacing)

    def layout_row(self, path, name, active=False, replacing=False):
        row = Gtk.Box(spacing=5)
        select = self.button(name, lambda: self.choose(path, replacing))
        # The editable version already appears under My Layouts. Keep
        # the original available for copying without overwriting that file.
        original = path.resolve().parent in template_folders() and template_copy(path).exists()
        if original and replacing:
            return
        select.set_sensitive(not active and not original)
        select.set_hexpand(True)
        select.get_child().set_ellipsize(Pango.EllipsizeMode.END)
        select.get_child().set_xalign(0)
        select.set_tooltip_text(name)
        row.append(select)
        if not replacing:
            row.append(self.button(tr('复制'), lambda: self.duplicate(path, name)))
            if path.resolve().parent not in template_folders() and not path.is_symlink():
                row.append(self.button(tr('删除'), lambda: self.confirm_delete(path), "danger-action"))
        self.body.append(row)

    def duplicate(self, path, name):
        self.page(tr('复制布局'), self.layouts)
        self.note(tr('布局名称'))
        entry = Gtk.Entry()
        entry.set_text(name + tr(' 副本'))
        self.body.append(entry)

        def save():
            title = entry.get_text().strip()
            if not title or len(title.encode()) > 127:
                self.message(tr('请输入布局名称，最多 127 个 UTF-8 字节。'))
                return
            try:
                source = self.layout if path == self.path else self.check_layout(str(path))
                if not source:
                    raise ValueError(tr('当前布局无效。'))
                dest = self.copy_layout(source, title)
            except (OSError, ValueError, TypeError) as exc:
                self.message(str(exc))
                return
            self.page(tr('已复制布局'), self.layouts)
            self.note(title)
            self.body.append(self.button(tr('切换到副本'), lambda: self.choose(dest), "suggested-action"))
            self.body.append(self.button(tr('查看我的布局'), self.layouts))
        self.body.append(self.button(tr('保存副本'), save, "suggested-action"))

    def confirm_delete(self, path):
        try:
            if path.is_symlink() or path.resolve().parent in template_folders() or not path.is_file():
                raise ValueError(tr('此布局无法删除。'))
            if path.samefile(self.path):
                self.layouts(replacing=True)
                return
            before = path.stat()
            name = layout_name(self.check_layout(str(path)), path)
        except (OSError, RuntimeError, ValueError) as exc:
            self.message(str(exc))
            return
        self.page(tr('删除布局'), self.layouts)
        self.note(trf('将「{0}」移到回收站？', name))
        self.body.append(self.button(tr('取消'), self.layouts))

        def remove():
            try:
                now = path.stat()
                if (path.is_symlink() or path.samefile(self.path) or not os.path.samestat(before, now)
                        or before.st_mtime_ns != now.st_mtime_ns or before.st_size != now.st_size):
                    raise ValueError(tr('布局已更改，请返回列表重新选择。'))
                try:
                    Gio.File.new_for_path(str(path)).trash(None)
                except GLib.Error as exc:
                    if not exc.matches(Gio.io_error_quark(), Gio.IOErrorEnum.NOT_SUPPORTED):
                        raise
                    # Some nested / removable mounts do not provide a desktop
                    # trash. Keep the operation reversible on that same mount.
                    trash = path.parent / ".touch2key-trash"
                    trash.mkdir(mode=0o700, exist_ok=True)
                    if trash.is_symlink():
                        raise ValueError(tr('本地回收站路径不可用。'))
                    path.rename(trash / (uuid.uuid4().hex + ".json"))
                    self.layouts()
                    self.note(tr('已移入布局目录的 .touch2key-trash 回收站。'))
                    return
            except (OSError, GLib.Error, ValueError) as exc:
                self.message(trf('未删除布局。{0}', exc))
                return
            self.layouts()
        self.body.append(self.button(tr('确认移到回收站'), remove, "danger-action"))

    def new_layout(self):
        self.page(tr('新建布局'), self.layouts)
        self.note(tr('将复制当前布局的控件和设置，创建后立即切换。'))
        entry = Gtk.Entry()
        entry.set_text(tr('新布局'))
        self.body.append(entry)

        def create():
            title = entry.get_text().strip()
            if not title or len(title.encode()) > 127:
                self.message(tr('请输入布局名称，最多 127 个 UTF-8 字节。'))
                return
            try:
                source = self.layout
                if not source:
                    raise ValueError(tr('当前布局无效。'))
                dest = self.copy_layout(source, title)
            except (OSError, ValueError, TypeError) as exc:
                self.message(str(exc))
                return
            self.choose(dest)
        self.body.append(self.button(tr('创建并切换'), create, "suggested-action"))

    def choose(self, path, replacing=False):
        try:
            path = path.absolute()
            if not path.is_file():
                raise ValueError(tr('布局文件不可用。'))
            if path.resolve().parent in template_folders():
                saved = template_copy(path)
                if saved.exists():
                    path = saved
            candidate = self.check_layout(str(path))
            reason = os.environ.get("T2K_USBIP_DISABLED")
            if (reason and candidate["controllers"] != self.layout.get("controllers")
                    and any(c["backend"] == "usbip" for c in candidate["controllers"])):
                raise ValueError(reason)
            command = ("replace " if replacing else "layout ") + str(path)
            self.send(command)
        except (OSError, ValueError, KeyError, TypeError) as exc:
            self.message(str(exc))

    def confirm_exit(self):
        self.page(tr('确认退出'), self.dismiss)
        game = os.environ.get("T2K_LAUNCHES_GAME") == "1"
        self.note(tr('将结束由 Touch2Key 启动的游戏并关闭覆盖层。未保存的进度可能丢失。')
                  if game else tr('将关闭覆盖层并释放模拟输入。外部启动的游戏会继续运行。'))
        cancel = self.button(tr('取消，返回游戏'), self.dismiss)
        self.body.append(cancel)
        self.body.append(self.button(exit_title(), lambda: self.send("exit-game" if game else "exit-tool"),
                                     "danger-action"))
        cancel.grab_focus()
