#!/usr/bin/env python3
"""Touch2Key 布局编辑器（GTK4 + Cairo/Pango）。

入口:
    python3 editor.py --layout PATH --touch2key PATH [--in-game] [--output PATH]
"""
from __future__ import annotations

from pathlib import Path

import argparse
import cairo
import copy
import json
import math
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import traceback
import uuid

import gi

gi.require_version("Gtk", "4.0")
gi.require_version("Gdk", "4.0")
from gi.repository import Gdk, Gio, GLib, Gtk

try:
    from .i18n import (tr, trf, available_locales, get_language_preference,
                       save_language_preference, set_language, get_language,
                       LANGUAGE_NAMES)
except ImportError:
    from i18n import (tr, trf, available_locales, get_language_preference,
                      save_language_preference, set_language, get_language,
                      LANGUAGE_NAMES)

# 兼容直接从 editor/ 目录执行、作为模块导入以及从仓库根目录执行。
try:
    from canvas import EditorCanvas, TYPE_LABELS
    from quick_menu import (QuickMenu, MODES, set_game_content, native_canvas, layout_name,
                             layout_folder, template_folders, prepare_sway_x11_window)
    from panels import (binding_panel, settings_panel, sync_button_label, occupied_inputs,
                         ensure_controller, sync_controllers)
except ImportError:
    from .canvas import EditorCanvas, TYPE_LABELS
    from .quick_menu import (QuickMenu, MODES, set_game_content, native_canvas, layout_name,
                             layout_folder, template_folders, prepare_sway_x11_window)
    from .panels import (binding_panel, settings_panel, sync_button_label, occupied_inputs,
                         ensure_controller, sync_controllers)


APP_ID = "io.touch2key.Editor"
def control_types():
    return (
        ("button", tr('普通按键'), tr('映射键鼠、手柄按键或组合键')),
        ("joystick", tr('摇杆'), tr('手柄模拟轴或键盘四向按键')),
        ("dpad", tr('十字键'), tr('手柄方向帽或键盘四向按键')),
        ("touchpad", tr('触控板'), tr('触控板平移与区域手势')),
        ("toggle_gui", "GUI", tr('固定键：显示/隐藏 overlay 控件（四圆角不可更改）')),
    )


CSS = r"""
window.editor-window {
    background-color: #070b12;
    color: #e6f0fb;
    font-family: "Noto Sans CJK SC", "Noto Sans SC", "Noto Sans", Sans;
    font-size: 13px;
}
window.editor-window.in-game {
    background-color: transparent;
}
.editor-root { background-color: transparent; }
window.quick-menu { background-color: rgba(0, 4, 10, 0.28); }
.quick-menu button.menu-shade,
.quick-menu button.menu-shade:hover,
.quick-menu button.menu-shade:active,
.quick-menu button.menu-shade:checked {
    background: transparent;
    border: none;
    box-shadow: none;
    padding: 0;
}
.quick-menu .menu-panel {
    background-color: rgba(12, 21, 34, 0.97);
    border-left: 1px solid rgba(160, 204, 255, 0.22);
    padding: 18px;
}
.quick-menu .menu-heading { font-weight: 800; font-size: 19px; }
.quick-menu .menu-note { color: #aec4de; font-size: 12px; }
.quick-menu button { min-height: 39px; }
.quick-menu togglebutton:checked, .quick-menu button.toggle:checked {
    background-color: #1c619d; border-color: #5baee8;
}
.quick-menu button.t2k-panels-key { min-height: 35px; }
.quick-menu button.t2k-panels-key-active { background-color: #236dcc; }
.topbar {
    background-color: rgba(13, 20, 32, 0.96);
    border: 1px solid rgba(112, 158, 214, 0.22);
    border-radius: 15px;
    padding: 7px 9px;
    box-shadow: 0 8px 28px rgba(0, 0, 0, 0.36);
}
.in-game .topbar { background-color: rgba(10, 16, 26, 0.76); }
.brand-badge {
    background-color: #1d7fd1;
    color: #ffffff;
    font-weight: 800;
    border-radius: 9px;
    padding: 5px 8px;
    min-width: 34px;
}
.brand-title { color: #f2f7ff; font-weight: 700; font-size: 14px; }
.brand-sub { color: #8198b3; font-size: 10.5px; }
.tb-title { font-weight: 700; color: #f1f7ff; }
.tb-sub { font-size: 10.5px; color: #7790ad; }
.panel-card {
    background-color: rgba(12, 19, 31, 0.96);
    border: 1px solid rgba(112, 158, 214, 0.20);
    border-radius: 15px;
    box-shadow: 0 8px 28px rgba(0, 0, 0, 0.34);
}
.in-game .panel-card { background-color: rgba(9, 15, 25, 0.84); }
.panel-head {
    border-bottom: 1px solid rgba(112, 158, 214, 0.13);
    padding: 10px 12px 8px 12px;
}
.panel-content { padding: 10px; }
.inspector-tabs { padding: 6px 10px 2px 10px; }
.section-card {
    background-color: rgba(20, 31, 48, 0.76);
    border: 1px solid rgba(110, 155, 210, 0.15);
    border-radius: 12px;
    padding: 10px;
    margin-bottom: 8px;
}
.section-title { font-weight: 700; color: #e7f2ff; font-size: 13px; }
.section-sub { color: #8298b2; font-size: 10.5px; }
.inspector-hint { color: #8399b3; font-size: 11px; }
.layer-row { padding: 7px 8px; border-radius: 9px; }
window.editor-window list, window.editor-window list row {
    background-color: transparent;
    color: #e8f2ff;
}
window.editor-window list row:selected { background-color: #164978; }
window.editor-window popover contents {
    background-color: #101b2b;
    color: #edf5ff;
    border: 1px solid #31455e;
}
.listbox { background-color: transparent; }
.listbox row { background-color: transparent; border-radius: 9px; }
.listbox row:hover { background-color: rgba(88, 138, 198, 0.13); }
.listbox row:selected { background-color: rgba(44, 125, 201, 0.28); }
.ctl-row { padding: 5px 6px; }
.dot-button { color: #4aa8ff; }
.dot-toggle_gui { color: #9bd0ff; }
.dot-joystick { color: #ffad44; }
.dot-dpad { color: #ad7dff; }
.dot-touchpad { color: #35d9bd; }
.dot-layer_switch_button, .dot-layer_switch { color: #ff8a4c; }
.control-id { color: #e8f2ff; font-weight: 600; }
.control-meta { color: #8197b0; font-size: 10.5px; }
.muted-label { color: #8298b2; font-size: 11px; }
.error-label { color: #ff8f98; font-size: 11px; }
.small-value { color: #9cc9ff; font-size: 11px; font-family: monospace; }
button, togglebutton {
    min-height: 32px;
    padding: 3px 9px;
    border-radius: 9px;
    border: 1px solid rgba(116, 156, 204, 0.22);
    background-color: rgba(27, 41, 61, 0.88);
    background-image: none;
    color: #e2edf9;
    box-shadow: none;
    text-shadow: none;
    font-weight: 500;
}
button:hover, togglebutton:hover {
    background-color: rgba(40, 62, 91, 0.96);
    border-color: rgba(104, 173, 240, 0.46);
}
button:active, togglebutton:active { background-color: rgba(33, 91, 145, 0.95); }
button.active, togglebutton.active {
    background-color: rgba(29, 112, 186, 0.84);
    border-color: rgba(103, 191, 255, 0.72);
    color: #ffffff;
}
button:disabled { color: #5f7187; background-color: rgba(21, 30, 44, 0.56); }
button.compact { padding: 2px 7px; min-width: 30px; }
button.suggested-action {
    background-color: #1b82d8;
    border-color: rgba(133, 207, 255, 0.76);
    color: #ffffff;
    font-weight: 700;
}
button.suggested-action:hover { background-color: #2593ec; }
button.danger-action {
    background-color: rgba(166, 44, 58, 0.88);
    border-color: rgba(255, 138, 148, 0.58);
    color: #ffffff;
}
button.ghost { background-color: transparent; border-color: transparent; }
button.ghost:hover { background-color: rgba(81, 125, 178, 0.16); }
entry, spinbutton, combobox button {
    min-height: 32px;
    border-radius: 8px;
    border: 1px solid rgba(113, 153, 199, 0.25);
    background-color: rgba(7, 12, 20, 0.62);
    color: #e8f2ff;
    padding: 2px 7px;
}
entry:focus, spinbutton:focus { border-color: rgba(91, 180, 255, 0.9); }
spinbutton entry { background-color: transparent; border: none; min-height: 26px; }
scale.horizontal { min-height: 30px; padding: 0 10px; }
scale.horizontal trough, scale.horizontal highlight {
    min-height: 6px;
    border: none;
    border-radius: 8px;
    background: #34465b;
    box-shadow: none;
}
scale.horizontal highlight { min-width: 0; margin: 0; background: #358eda; }
scale.horizontal slider {
    min-width: 16px; min-height: 16px;
    margin: -7px;
    background: #d8eeff;
    border: 2px solid #318bd6;
    border-radius: 50%;
    box-shadow: 0 1px 3px rgba(0, 0, 0, 0.28);
}
scale.horizontal slider:hover, scale.horizontal slider:active { background: #ffffff; }
switch { min-width: 40px; min-height: 22px; }
switch:checked { background-color: #238fe8; }
scrolledwindow, scrolledwindow junction, scrollbar, scrollbar trough, scrollbar range {
    background: transparent;
    border: none;
    box-shadow: none;
}
scrollbar slider {
    min-width: 8px; min-height: 8px; margin: 2px;
    border: none; border-radius: 6px; background: #415773;
}
scrollbar.vertical slider { min-height: 36px; }
scrollbar.horizontal slider { min-width: 36px; }
scrollbar slider:hover, scrollbar slider:active { background: #6887a9; }
separator { background-color: rgba(112, 150, 195, 0.15); min-height: 1px; }
.exit-float {
    background-color: rgba(18, 30, 47, 0.94);
    border: 1px solid rgba(108, 184, 250, 0.62);
    border-radius: 22px;
    padding: 7px 15px;
    min-height: 38px;
    font-weight: 700;
    color: #f0f8ff;
    box-shadow: 0 8px 24px rgba(0, 0, 0, 0.48);
}
.exit-float:hover { background-color: rgba(28, 57, 88, 0.98); border-color: #83cbff; }
.popover {
    background-color: rgba(10, 17, 29, 0.98);
    border: 1px solid rgba(108, 156, 214, 0.30);
    border-radius: 13px;
    padding: 8px;
    box-shadow: 0 12px 36px rgba(0, 0, 0, 0.50);
}
.popover-title { font-weight: 700; color: #f0f7ff; font-size: 13px; }
.popover-sub { color: #8299b4; font-size: 11px; }
button.template-shade {
    background: rgba(0, 0, 0, 0.46);
    border: none;
    border-radius: 0;
    box-shadow: none;
    padding: 0;
}
button.template-shade:hover, button.template-shade:active {
    background: rgba(0, 0, 0, 0.46);
}
.toast {
    background-color: rgba(11, 20, 33, 0.97);
    border: 1px solid rgba(99, 166, 230, 0.48);
    border-radius: 12px;
    padding: 9px 14px;
    color: #eaf5ff;
    box-shadow: 0 9px 30px rgba(0, 0, 0, 0.44);
}
.toast.error { background-color: rgba(54, 18, 25, 0.97); border-color: rgba(255, 128, 140, 0.72); color: #ffe9ec; }
.tab-btn { border-radius: 8px; min-height: 30px; }
"""


def _clear_container(widget):
    child = widget.get_first_child()
    while child is not None:
        nxt = child.get_next_sibling()
        widget.remove(child)
        child = nxt


def _install_css(display):
    if display is None:
        return
    provider = Gtk.CssProvider()
    loaded = False
    if hasattr(provider, "load_from_string"):
        try:
            provider.load_from_string(CSS)
            loaded = True
        except Exception:
            pass
    if not loaded:
        for data in (CSS, CSS.encode("utf-8")):
            try:
                provider.load_from_data(data)
                loaded = True
                break
            except Exception:
                continue
    if not loaded:
        try:
            provider.load_from_data(CSS.encode("utf-8"), -1)
            loaded = True
        except Exception:
            pass
    if loaded:
        try:
            Gtk.StyleContext.add_provider_for_display(
                display, provider, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION
            )
        except Exception:
            pass


def _is_number(value):
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)


def _byte_len(text):
    return len(text.encode("utf-8"))


def _resolve_binary(path):
    if not path:
        return None
    expanded = os.path.expanduser(path)
    if os.path.sep in expanded:
        candidate = os.path.abspath(expanded)
        # Linux appends this suffix to /proc/self/exe after a live upgrade.
        if candidate.endswith(" (deleted)") and not os.path.exists(candidate):
            candidate = candidate.removesuffix(" (deleted)")
        return candidate if os.path.isfile(candidate) and os.access(candidate, os.X_OK) else None
    found = shutil.which(expanded)
    if found:
        return found
    if os.path.isfile(expanded) and os.access(expanded, os.X_OK):
        return os.path.abspath(expanded)
    return None


def _validate_file(path, binary):
    if not binary:
        return False, tr('找不到可执行的 touch2key，无法校验布局。')
    try:
        proc = subprocess.run(
            [binary, "validate", path],
            capture_output=True,
            text=True,
            timeout=20,
        )
    except subprocess.TimeoutExpired:
        return False, tr('touch2key validate 校验超时。')
    except OSError as exc:
        return False, trf('无法运行 touch2key validate：{0}', exc)
    if proc.returncode != 0:
        detail = (proc.stderr or proc.stdout or "").strip()
        if len(detail) > 900:
            detail = detail[:900] + "…"
        return False, tr('布局校验失败。') + ("\n" + detail if detail else "")
    return True, ""


def _write_validated(target, layout, binary_path, *, create=False):
    """Validate the candidate through touch2key validate, then atomically replace target."""
    try:
        payload = json.dumps(layout, ensure_ascii=False, indent=2, allow_nan=False) + "\n"
    except (TypeError, ValueError) as exc:
        return False, trf('无法序列化布局：{0}', exc)
    binary = _resolve_binary(binary_path)
    if not binary:
        return False, trf('找不到可执行的 touch2key：{0}', binary_path)
    target = os.path.abspath(os.path.expanduser(target))
    directory = os.path.dirname(target) or "."
    if not os.path.isdir(directory):
        return False, trf('目标目录不存在：{0}', directory)
    try:
        mode = stat.S_IMODE(os.stat(target).st_mode)
    except OSError:
        mode = 0o644
    tmp_path = None
    try:
        fd, tmp_path = tempfile.mkstemp(
            prefix="." + os.path.basename(target) + ".", suffix=".tmp", dir=directory
        )
        with os.fdopen(fd, "w", encoding="utf-8") as stream:
            stream.write(payload)
            stream.flush()
            os.fsync(stream.fileno())
        try:
            os.chmod(tmp_path, mode)
        except OSError:
            pass
        ok, message = _validate_file(tmp_path, binary)
        if not ok:
            return False, message
        if create:
            # Publish only a complete, validated document, never replace a copy.
            os.link(tmp_path, target)
            os.unlink(tmp_path)
        else:
            os.replace(tmp_path, target)
        tmp_path = None
        try:
            dir_fd = os.open(directory, os.O_RDONLY)
            try:
                os.fsync(dir_fd)
            finally:
                os.close(dir_fd)
        except OSError:
            pass
        return True, target
    except OSError as exc:
        return False, trf('写入布局失败：{0}', exc)
    finally:
        if tmp_path:
            try:
                os.unlink(tmp_path)
            except OSError:
                pass


def _copy_layout(layout, name, binary_path, folder=None):
    folder = Path(folder) if folder else layout_folder()
    folder.mkdir(mode=0o700, parents=True, exist_ok=True)
    target = folder / (uuid.uuid4().hex + ".json")
    candidate = copy.deepcopy(layout)
    candidate["name"] = name
    sync_controllers(candidate)
    ok, message = _write_validated(target, candidate, binary_path, create=True)
    if not ok:
        raise ValueError(message)
    return target


def _load_layout_file(path):
    with open(path, "r", encoding="utf-8") as stream:
        data = json.load(stream)
    if not isinstance(data, dict):
        raise ValueError(tr('布局文件根节点必须是 JSON 对象'))
    orientations = data.get("orientations")
    if not isinstance(orientations, dict):
        raise ValueError(tr('布局缺少 orientations 对象'))
    valid_names = []
    for name in ("landscape", "portrait"):
        orient = orientations.get(name)
        if isinstance(orient, dict):
            layers = orient.get("layers")
            if not isinstance(layers, list) or not layers:
                raise ValueError(trf('{0} 缺少非空 layers 数组', name))
            if any(not isinstance(layer, dict) for layer in layers):
                raise ValueError(trf('{0} 的 layers 含非对象条目', name))
            old_menu = any(l["id"] == "gui" and l.get("visible_when") == "layer_active:gui"
                           and l["uuid"] in ("t2k-lgui", "t2k-plgui") for l in layers)
            for layer in layers:
                scene = layer.get("visible_when")
                if old_menu and layer["id"] == "gui":
                    # Match upgrade_menu_layer in config.c, including copies
                    # of the old menu button with newly generated UUIDs.
                    def obsolete(c):
                        uid = c["uuid"]
                        if uid in ("t2k-resume", "t2k-presume"):
                            return c.get("target_layer") == "main"
                        if uid in ("t2k-exit", "t2k-pexit"):
                            return c.get("action") in ("exit", "exit_session")
                        action = c.get("action")
                        return action in ("edit_layout", "edit_settings") and uid in (
                            f"t2k-landscape-{action}", f"t2k-portrait-{action}")
                    layer["controls"] = [c for c in layer["controls"] if not obsolete(c)]
                    layer["visible_when"] = "always"
                    for c in layer["controls"]:
                        if c.get("visible_when", "always") == "always":
                            c["visible_when"] = "gui"
                if scene in ("camera", "gui") and all(
                        c.get("visible_when", "always") in ("always", scene) for c in layer["controls"]):
                    layer["visible_when"] = "always"
                    for c in layer["controls"]:
                        c["visible_when"] = scene
                for c in layer.get("controls", []):
                    if (c.get("type") in ("layer_switch", "layer_switch_button")
                            and c.get("target_layer") == "gui"
                            and (old_menu or (c.get("id") == "menu" and not c.get("swipe")
                                              and c["uuid"] in ("t2k-menu", "t2k-pmenu")))):
                        c.pop("target_layer")
                        c.pop("swipe", None)
                        c.setdefault("draggable", c.get("id") == "menu")
                        c.update(type="button", action="open_menu")
                    if c.get("label") == "Xbox Menu" and c.get("bind", {}).get("semantic") == "start":
                        sync_button_label(data, c)
                    if (c.get("action") in ("exit_session", "exit") and c.get("label") == "EXIT"
                            and c.get("uuid") in ("t2k-exit", "t2k-pexit")):
                        c.setdefault("auto_label", True)
                    if c.get("action") in ("exit_session", "exit"):
                        sync_button_label(data, c)
                # The session owns one menu icon, including for old layouts.
                layer["controls"] = [c for c in layer["controls"] if c.get("action") != "open_menu"]
            valid_names.append(name)
    if not valid_names:
        raise ValueError(tr('orientations 至少需要 landscape 或 portrait'))
    return data, valid_names


def _action_options(control):
    """Return the effective value and availability of each interaction."""
    kind = control.get("type", "button")
    layer = kind in ("layer_switch", "layer_switch_button")
    action = control.get("action")
    semantic = (control.get("bind") or {}).get("semantic")
    button = kind == "button" and bool(semantic) and not action
    wheel = semantic in ("wheel_up", "wheel_down")
    mouse = semantic in ("left_button", "middle_button", "right_button")
    repeat = int(control.get("repeat_ms", 0))
    follow = bool(control.get("follow_mouse"))
    toggle = bool(control.get("toggle"))
    swipe = bool(control.get("swipe"))
    fixed_gui = action == "toggle_gui"
    drag = bool(control.get("draggable", layer and control.get("id") == "menu")) if not fixed_gui else False
    swipe_ok = layer or (kind == "button" and action not in ("edit_layout", "edit_settings", "toggle_gui"))
    return {
        "toggle": (toggle, button and not wheel and not follow and not repeat),
        "follow_mouse": (follow, button and mouse and not toggle and not repeat),
        "repeat_ms": (repeat, button and not toggle and not follow),
        "draggable": (drag, layer and not fixed_gui and not swipe),
        "swipe": (swipe, swipe_ok and not drag),
    }


def _touchscreen_mapping(layout):
    """Only physical touch routing is fixed for the lifetime of a session."""
    touch = []
    raw_touch = layout.get("touchscreens")
    if isinstance(raw_touch, list):
        for item in raw_touch:
            if isinstance(item, dict):
                touch.append((item.get("device"), item.get("output")))
    return tuple(touch)


def _file_dialog_pick(parent, title, folder, callback):
    """In-process chooser so editor dialogs keep the editor app_id/keep-above state."""
    dialog = Gtk.Window(application=parent.get_application())
    dialog.set_title(title)
    dialog.set_transient_for(parent)
    dialog.set_modal(True)
    dialog.add_css_class("editor-window")
    dialog.set_default_size(760, 540)
    box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
    box.set_margin_top(10)
    box.set_margin_bottom(10)
    box.set_margin_start(10)
    box.set_margin_end(10)
    action = Gtk.FileChooserAction.SELECT_FOLDER if folder else Gtk.FileChooserAction.OPEN
    chooser = Gtk.FileChooserWidget(action=action)
    chooser.set_vexpand(True)
    if not folder:
        json_filter = Gtk.FileFilter()
        json_filter.set_name("JSON")
        json_filter.add_pattern("*.json")
        chooser.add_filter(json_filter)
    box.append(chooser)
    buttons = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
    buttons.set_halign(Gtk.Align.END)
    cancel = Gtk.Button(label=tr('取消'))
    accept = Gtk.Button(label=tr('选择'))
    accept.add_css_class("suggested-action")
    buttons.append(cancel)
    buttons.append(accept)
    box.append(buttons)
    dialog.set_child(box)

    def finish(_button=None):
        gfile = chooser.get_file() if folder else chooser.get_file()
        path = gfile.get_path() if gfile is not None else None
        dialog.destroy()
        if path:
            callback(path)

    cancel.connect("clicked", lambda _b: dialog.destroy())
    accept.connect("clicked", finish)
    dialog.present()


class EditorWindow(Gtk.ApplicationWindow):
    """Main GTK4 editor window and document controller."""

    def __init__(
        self,
        app,
        layout,
        layout_path,
        output_path,
        binary_path,
        in_game=False,
        initial_orientation=None,
        start_settings=False,
        on_language_change=None,
    ):
        super().__init__(application=app)
        self.app = app
        self.layout = layout
        self.layout_path = layout_path
        self.output_path = output_path
        self.binary_path = binary_path
        self.in_game = bool(in_game)
        self._on_language_change = on_language_change
        self.exit_code = 2
        self._exiting = False
        self._refreshing = True
        self._syncing = False
        self._initial_touchscreens = _touchscreen_mapping(layout)

        orientations = layout.get("orientations", {})
        valid = [name for name in ("landscape", "portrait") if isinstance(orientations.get(name), dict)]
        if not valid:
            raise ValueError(tr('布局没有可编辑的 orientation'))
        if initial_orientation in valid:
            self.orientation_name = initial_orientation
        elif "landscape" in valid:
            self.orientation_name = "landscape"
        else:
            self.orientation_name = valid[0]
        self.layer_index = 0
        if self.in_game:
            active = os.environ.get("T2K_LIVE_LAYER")
            self.layer_index = next((i for i, l in enumerate(orientations[self.orientation_name]["layers"])
                                     if l["id"] == active), 0)
        self.selected_control = None

        self.undo_stack = []
        self.redo_stack = []
        self._pending_before = None
        self._pending_key = None
        self._pending_time = 0.0
        self._baseline = self._snapshot()
        self._saved_snapshot = self._snapshot()

        self._geom_widgets = {}
        self._control_rows = []
        self._toast_source = 0
        self._exit_dragging = False
        self._exit_dragged = False
        self._template_overlay = None
        self._exit_drag_origin = (0.0, 0.0)
        self._exit_anchored = False

        self.set_title(tr('Touch2Key 编辑器'))
        self.add_css_class("editor-window")
        if self.in_game:
            self.add_css_class("in-game")
            self.set_decorated(False)
        else:
            self.set_default_size(1420, 900)
        _install_css(self.get_display())

        self.root_overlay = Gtk.Overlay()
        if self.in_game:
            set_game_content(self, self.root_overlay)
        else:
            self.set_child(self.root_overlay)
        self.canvas = EditorCanvas(
            self.layout,
            self.orientation_name,
            self.layer_index,
            in_game=self.in_game,
            on_select=self._on_canvas_select,
            on_begin_edit=self._on_begin_edit,
            on_end_edit=self._on_end_edit,
            on_live_change=self._on_canvas_live,
            on_commit_change=self._on_canvas_commit,
            on_notice=self._show_message,
        )
        self._geometry_drag = None
        self.topbar = self._build_topbar()
        self.layers_panel = self._build_layers_panel()
        self.inspector_panel = self._build_inspector_panel()
        self.exit_widget = self._build_exit_button()
        self.toast_revealer, self.toast_label, self.toast_box = self._build_toast()
        self._assemble_shell()
        self._build_selection_actions()

        key_controller = Gtk.EventControllerKey.new()
        key_controller.set_propagation_phase(Gtk.PropagationPhase.CAPTURE)
        key_controller.connect("key-pressed", self._on_key_pressed)
        self.add_controller(key_controller)
        self.connect("close-request", self._on_close_request)

        self._refreshing = False
        self._refresh_all()
        self._build_settings_page()
        self._build_control_inspector()
        self._show_inspector_tab("settings" if start_settings else "control")

        self._sway_x11_override = (
            prepare_sway_x11_window(self) if self.in_game else False
        )
        self._sway_overlay = bool(
            not self._sway_x11_override and self.in_game and
            os.environ.get("SWAYSOCK") and not os.environ.get("T2K_EDITOR_NESTED")
        )
        if self.in_game and not self._sway_overlay and not self._sway_x11_override:
            self.fullscreen()
        self.present()
        if self.in_game:
            if self._sway_overlay:
                # Sway renders xdg-fullscreen views over an opaque black
                # background; make the editor a floating full-output window
                # instead so its transparent background shows the game below.
                GLib.idle_add(self._ensure_sway_overlay)
                for delay in (80, 220, 500):
                    GLib.timeout_add(delay, self._ensure_sway_overlay)
            elif not self._sway_x11_override:
                self.fullscreen()
                GLib.idle_add(self._ensure_fullscreen)
        GLib.idle_add(self._focus_canvas)

    def _ensure_sway_overlay(self):
        if not getattr(self, "_sway_overlay", False) or getattr(self, "_exiting", False):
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

    def capture_ui_state(self):
        self._finalize_pending()
        control = self.canvas.get_selected_control()
        return {
            "orientation": self.orientation_name,
            "layer": self.layer_index,
            "selected_id": control.get("id") if isinstance(control, dict) else None,
            "tab": getattr(self, "_current_tab", "control"),
            "undo": list(self.undo_stack),
            "redo": list(self.redo_stack),
            "baseline": self._baseline,
            "saved": self._saved_snapshot,
            "preview": bool(self.canvas.preview),
            "preview_scene": self.canvas.preview_scene,
        }

    def restore_ui_state(self, state):
        orientations = self.layout.get("orientations", {})
        orientation = state.get("orientation")
        if isinstance(orientations.get(orientation), dict):
            self.orientation_name = orientation
        layers = orientations.get(self.orientation_name, {}).get("layers", [])
        if layers:
            self.layer_index = max(0, min(int(state.get("layer", 0)), len(layers) - 1))
        self.undo_stack = list(state.get("undo") or [])
        self.redo_stack = list(state.get("redo") or [])
        self._baseline = state.get("baseline") or self._snapshot()
        self._saved_snapshot = state.get("saved") or self._snapshot()
        self._refresh_all()
        selected_id = state.get("selected_id")
        control = None
        if selected_id is not None:
            control = next(
                (c for c in self._orientation_controls()
                 if isinstance(c, dict) and c.get("id") == selected_id),
                None,
            )
        self._select_control(control, open_tab=False)
        self._show_inspector_tab(state.get("tab", "control"))
        if state.get("preview"):
            self.preview_btn.set_active(True)
            scene = state.get("preview_scene", "gui")
            self.canvas.preview_scene = scene if scene in ("gui", "camera") else "gui"
            self.scene_btn.set_label(
                tr('相机') if self.canvas.preview_scene == "camera" else "GUI")
            self.scene_btn.set_visible(True)
            self.canvas.refresh()
        self._update_panel_opacity()

    def _ensure_fullscreen(self):
        if self.in_game:
            self.fullscreen()
        return False

    def _focus_canvas(self):
        self.canvas.grab_focus()
        return False

    # ------------------------------------------------------------------ shell/UI
    def _assemble_shell(self):
        if self.in_game:
            self.root_overlay.set_child(native_canvas(self, self.canvas))
            # Keep every action reachable on narrow logical displays.
            tools = Gtk.ScrolledWindow(halign=Gtk.Align.FILL, valign=Gtk.Align.START)
            tools.set_policy(Gtk.PolicyType.AUTOMATIC, Gtk.PolicyType.NEVER)
            tools.set_propagate_natural_height(True)
            tools.set_margin_top(10)
            tools.set_margin_start(12)
            tools.set_margin_end(12)
            self.topbar.set_halign(Gtk.Align.CENTER)
            tools.set_child(self.topbar)
            self.root_overlay.add_overlay(tools)
            self.root_overlay.set_measure_overlay(tools, False)

            self.layers_panel.set_halign(Gtk.Align.START)
            self.layers_panel.set_valign(Gtk.Align.FILL)
            self.layers_panel.set_margin_start(12)
            self.layers_panel.set_margin_top(76)
            self.layers_panel.set_margin_bottom(72)
            self.root_overlay.add_overlay(self.layers_panel)
            self.root_overlay.set_measure_overlay(self.layers_panel, False)

            self.inspector_panel.set_halign(Gtk.Align.END)
            self.inspector_panel.set_valign(Gtk.Align.FILL)
            self.inspector_panel.set_margin_end(12)
            self.inspector_panel.set_margin_top(76)
            self.inspector_panel.set_margin_bottom(72)
            self.root_overlay.add_overlay(self.inspector_panel)
            self.root_overlay.set_measure_overlay(self.inspector_panel, False)
        else:
            base = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
            base.add_css_class("editor-root")
            self.topbar.set_margin_top(10)
            self.topbar.set_margin_start(12)
            self.topbar.set_margin_end(12)
            base.append(self.topbar)
            body = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=10)
            body.set_margin_top(10)
            body.set_margin_bottom(12)
            body.set_margin_start(12)
            body.set_margin_end(12)
            body.set_vexpand(True)
            body.append(self.layers_panel)
            workspace = Gtk.Overlay()
            workspace.set_hexpand(True)
            workspace.set_vexpand(True)
            workspace.set_child(self.canvas)
            body.append(workspace)
            body.append(self.inspector_panel)
            base.append(body)
            self.root_overlay.set_child(base)

        self.exit_widget.set_halign(Gtk.Align.CENTER)
        self.exit_widget.set_valign(Gtk.Align.END)
        self.exit_widget.set_margin_bottom(16)
        self.root_overlay.add_overlay(self.exit_widget)
        self.root_overlay.set_measure_overlay(self.exit_widget, False)

        self.toast_revealer.set_halign(Gtk.Align.CENTER)
        self.toast_revealer.set_valign(Gtk.Align.END)
        self.toast_revealer.set_margin_bottom(74)
        self.toast_revealer.set_margin_start(16)
        self.toast_revealer.set_margin_end(16)
        self.root_overlay.add_overlay(self.toast_revealer)
        self.root_overlay.set_measure_overlay(self.toast_revealer, False)

    def _build_selection_actions(self):
        self.selection_bar = Gtk.Box(spacing=5)
        self.selection_bar.add_css_class("topbar")
        self.selection_scene = Gtk.Label()
        self.selection_bar.append(self.selection_scene)
        self.selection_bar.append(self._tool_button(tr('复制'), tr('复制选中控件 (Ctrl+D)'), self._duplicate_selected))
        self.selection_bar.append(self._tool_button(tr('删除'), tr('删除选中控件 (Delete)'),
                                                    self._delete_selected, css_class="danger-action"))
        self.selection_anchor = Gtk.Box(halign=Gtk.Align.START, valign=Gtk.Align.START)
        self.selection_anchor.append(self.selection_bar)
        self.selection_anchor.set_visible(False)
        self.root_overlay.add_overlay(self.selection_anchor)
        self.canvas.connect("resize", lambda *_: GLib.idle_add(self._fit_panels))

    def _fit_panels(self):
        if self.in_game:
            width = self.root_overlay.get_width()
            desired = min(740, int(width * 0.67)) if self._current_tab == "binding" else 372
            self.inspector_panel.set_size_request(min(max(372, desired), max(1, width - 24)), -1)
            self.layers_panel.set_visible(self.panels_btn.get_active() and width >= 680)
        self._position_actions()

    def _position_actions(self):
        control = self.canvas.get_selected_control()
        show = (control is not None and not self.canvas.preview and self.canvas.get_mapped()
                and self._geometry_drag is None)
        self.selection_anchor.set_visible(show)
        if not show:
            return
        scene = {"camera": tr('仅相机'), "gui": tr('仅 GUI')}.get(control.get("visible_when"), "")
        self.selection_scene.set_label(scene)
        self.selection_scene.set_visible(bool(scene))
        ok, bounds = self.canvas.compute_bounds(self.root_overlay)
        if not ok:
            return
        x, y, w, h = self.canvas._control_px(control, self.canvas._compute_stage())
        sx = bounds.get_width() / max(1, self.canvas.get_width())
        sy = bounds.get_height() / max(1, self.canvas.get_height())
        cx = bounds.get_x() + (x + w * 0.5) * sx
        top = bounds.get_y() + y * sy
        bottom = top + h * sy
        bw = self.selection_bar.measure(Gtk.Orientation.HORIZONTAL, -1).natural
        bh = self.selection_bar.measure(Gtk.Orientation.VERTICAL, bw).natural
        # Keep the floating actions inside the visible canvas region. In-game
        # panels are overlays on top of a full-screen canvas, so account for
        # their edges as well; otherwise the buttons appear above the panels.
        min_x = bounds.get_x() + 6
        max_x = bounds.get_x() + bounds.get_width() - bw - 6
        min_y = bounds.get_y() + 6
        max_y = bounds.get_y() + bounds.get_height() - bh - 6
        if self.in_game:
            for panel in (self.layers_panel, self.inspector_panel):
                if not (panel.get_visible() and panel.get_mapped()):
                    continue
                okp, pb = panel.compute_bounds(self.root_overlay)
                if not okp:
                    continue
                if panel is self.layers_panel:
                    min_x = max(min_x, pb.get_x() + pb.get_width() + 6)
                else:
                    max_x = min(max_x, pb.get_x() - bw - 6)
        if max_x < min_x:
            max_x = min_x
        if max_y < min_y:
            max_y = min_y
        left = max(min_x, min(cx - bw / 2, max_x))
        if bottom + 12 <= max_y:
            ypos = bottom + 12
        elif top - bh - 12 >= min_y:
            ypos = top - bh - 12
        else:
            ypos = max(min_y, min(max_y, bottom + 12))
        self.selection_anchor.set_margin_start(round(left))
        self.selection_anchor.set_margin_top(round(ypos))

    @staticmethod
    def _tool_button(label, tooltip, callback, css_class=None, compact=True):
        button = Gtk.Button(label=label)
        button.set_tooltip_text(tooltip)
        if compact:
            button.add_css_class("compact")
        if css_class:
            button.add_css_class(css_class)
        button.connect("clicked", lambda _b: callback())
        return button

    def _refresh_title(self):
        text = layout_name(self.layout, self.layout_path)
        self.layout_title.set_text(text)
        self.layout_title.set_tooltip_text(text)

    def _build_topbar(self):
        bar = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=5)
        bar.add_css_class("topbar")
        bar.set_valign(Gtk.Align.CENTER)

        brand = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=7)
        badge = Gtk.Label(label="T2K")
        badge.add_css_class("brand-badge")
        badge.set_valign(Gtk.Align.CENTER)
        brand.append(badge)
        brand_text = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=0)
        title = Gtk.Label(label="Touch2Key")
        title.add_css_class("brand-title")
        title.set_halign(Gtk.Align.START)
        sub = self.layout_title = Gtk.Label(max_width_chars=16, ellipsize=3)
        self._refresh_title()
        sub.add_css_class("brand-sub")
        sub.set_halign(Gtk.Align.START)
        brand_text.append(title)
        brand_text.append(sub)
        brand.append(brand_text)
        bar.append(brand)
        bar.append(self._vsep())

        orient_box = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=3)
        self.orient_buttons = {}
        for name, label in (("landscape", tr('横屏')), ("portrait", tr('竖屏'))):
            btn = Gtk.Button(label=label)
            btn.add_css_class("compact")
            btn.set_tooltip_text(tr('编辑横屏布局') if name == "landscape" else tr('编辑竖屏布局'))
            btn.connect("clicked", lambda _b, n=name: self._on_orientation_clicked(n))
            orient_box.append(btn)
            self.orient_buttons[name] = btn
        bar.append(orient_box)

        bar.append(self._vsep())

        self.undo_btn = self._tool_button("↶", tr('撤销 (Ctrl+Z)'), self._undo)
        self.redo_btn = self._tool_button("↷", tr('重做 (Ctrl+Shift+Z)'), self._redo)
        bar.append(self.undo_btn)
        bar.append(self.redo_btn)

        self.add_menu_btn = self._make_add_menu_button(tr('＋ 控件'))
        bar.append(self.add_menu_btn)
        bar.append(self._vsep())

        bar.append(self._grid_button())

        self.preview_btn = Gtk.ToggleButton(label=tr('预览'))
        self.preview_btn.add_css_class("compact")
        self.preview_btn.set_tooltip_text(tr('隐藏编辑标记，让两侧面板保持半透明'))
        self.preview_btn.connect("toggled", self._on_preview_toggled)
        bar.append(self.preview_btn)
        self.scene_btn = self._tool_button("GUI", tr('切换 GUI 和相机预览，不向游戏发送输入'), self._switch_preview_scene)
        self.scene_btn.set_visible(False)
        bar.append(self.scene_btn)

        self.import_btn = self._tool_button(tr('导入'), tr('从 JSON 文件导入布局（可撤销）'), self._import_layout)
        self.export_btn = self._tool_button(tr('导出'), tr('校验并另存一份布局 JSON'), self._export_layout)
        bar.append(self.import_btn)
        bar.append(self.export_btn)
        self.panels_btn = Gtk.ToggleButton(label=tr('面板'))
        self.panels_btn.add_css_class("compact")
        self.panels_btn.set_active(True)
        self.panels_btn.set_tooltip_text(tr('显示或隐藏左右面板，便于操作边缘控件'))
        self.panels_btn.connect("toggled", self._on_panels_toggled)
        bar.append(self.panels_btn)
        self.save_btn = self._tool_button(
            tr('保存'), tr('保存并继续编辑 (Ctrl+S)'),
            self._save, css_class="suggested-action", compact=False
        )
        bar.append(self.save_btn)
        return bar

    @staticmethod
    def _vsep():
        sep = Gtk.Separator(orientation=Gtk.Orientation.VERTICAL)
        sep.set_margin_top(5)
        sep.set_margin_bottom(5)
        sep.set_margin_start(3)
        sep.set_margin_end(3)
        return sep

    def _make_add_menu_button(self, label):
        button = Gtk.MenuButton(label=label)
        button.set_always_show_arrow(False)
        if label.startswith("＋"):
            button.set_tooltip_text(tr('添加控件'))
        popover = Gtk.Popover()
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=6)
        box.set_margin_top(10)
        box.set_margin_bottom(10)
        box.set_margin_start(10)
        box.set_margin_end(10)
        box.set_size_request(272, -1)
        def clear():
            while box.get_first_child():
                box.remove(box.get_first_child())

        def add(_button, kind):
            popover.popdown()
            self._add_control(kind)

        def make_item(dot_kind, title, desc, on_click):
            item = Gtk.Button()
            item_content = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
            dot = Gtk.Label(label="●")
            dot.add_css_class("dot-" + dot_kind)
            dot.set_valign(Gtk.Align.CENTER)
            item_content.append(dot)
            text_box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=1)
            nlabel = Gtk.Label(label=title)
            nlabel.set_halign(Gtk.Align.START)
            dlabel = Gtk.Label(label=desc)
            dlabel.add_css_class("control-meta")
            dlabel.set_halign(Gtk.Align.START)
            text_box.append(nlabel)
            text_box.append(dlabel)
            item_content.append(text_box)
            item.set_child(item_content)
            item.connect("clicked", lambda _b: on_click())
            return item

        def show_sub(ctype, name, desc):
            clear()
            header = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
            back = Gtk.Button(label=tr('返回'))
            back.connect("clicked", lambda _b: show_main())
            heading = Gtk.Label(label=name, xalign=0, hexpand=True)
            heading.add_css_class("popover-title")
            header.append(back)
            header.append(heading)
            box.append(header)
            sub = Gtk.Label(label=desc)
            sub.add_css_class("popover-sub")
            sub.set_halign(Gtk.Align.START)
            box.append(sub)
            detail = tr('手柄模拟轴（左/右摇杆）') if ctype == "joystick" else tr('手柄方向帽（八向）')
            box.append(make_item(ctype, tr('手柄'), detail, lambda: add(None, ctype)))
            box.append(make_item(ctype, tr('键盘'), tr('键盘四向按键（WASD）'), lambda: add(None, "key_" + ctype)))

        def show_main():
            clear()
            title = Gtk.Label(label=tr('添加控件'))
            title.add_css_class("popover-title")
            title.set_halign(Gtk.Align.START)
            box.append(title)
            sub = Gtk.Label(label=tr('可设置为始终显示、仅相机或仅 GUI'))
            sub.add_css_class("popover-sub")
            sub.set_halign(Gtk.Align.START)
            box.append(sub)
            for ctype, name, desc in control_types():
                if ctype in ("joystick", "dpad"):
                    box.append(make_item(
                        ctype, name, desc,
                        lambda c=ctype, n=name, d=desc: show_sub(c, n, d),
                    ))
                else:
                    box.append(make_item(ctype, name, desc, lambda k=ctype: add(None, k)))

        popover.connect("closed", lambda _p: show_main())
        show_main()
        popover.set_child(box)
        button.set_popover(popover)
        return button

    def _build_layers_panel(self):
        panel = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=0)
        panel.add_css_class("panel-card")
        panel.set_size_request(222, -1)
        head = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=6)
        head.add_css_class("panel-head")
        title = Gtk.Label(label=tr('全部控件'))
        title.add_css_class("section-title")
        title.set_hexpand(True)
        title.set_halign(Gtk.Align.START)
        self.layer_count_label = Gtk.Label(label="")
        self.layer_count_label.add_css_class("muted-label")
        head.append(title)
        if not self.in_game:
            head.append(self._tool_button(tr('底图'), tr('加载当前方向的 PNG 截图，再点一次清除'), self._choose_background))
        head.append(self.layer_count_label)
        panel.append(head)

        content = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=7)
        content.add_css_class("panel-content")
        content.set_vexpand(True)

        self.side_add_btn = self._make_add_menu_button(tr('＋ 添加控件'))
        content.append(self.side_add_btn)

        ctl_scroller = Gtk.ScrolledWindow()
        ctl_scroller.set_overlay_scrolling(False)
        ctl_scroller.set_policy(Gtk.PolicyType.NEVER, Gtk.PolicyType.AUTOMATIC)
        ctl_scroller.set_vexpand(True)
        ctl_scroller.set_min_content_height(150)
        self.control_list = Gtk.ListBox()
        self.control_list.set_selection_mode(Gtk.SelectionMode.SINGLE)
        self.control_list.connect("row-activated", self._on_control_row_activated)
        ctl_scroller.set_child(self.control_list)
        content.append(ctl_scroller)

        panel.append(content)
        return panel

    def _build_inspector_panel(self):
        panel = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=0)
        panel.add_css_class("panel-card")
        panel.set_size_request(372, -1)
        self.inspector_panel = panel

        head = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=6)
        head.add_css_class("panel-head")
        title = Gtk.Label(label=tr('检查器'))
        title.add_css_class("section-title")
        title.set_hexpand(True)
        title.set_halign(Gtk.Align.START)
        collapse = self._tool_button(tr('收起 ›'), tr('隐藏左右面板以操作屏幕边缘'), lambda: self._set_panels_visible(False), css_class="ghost")
        head.append(title)
        head.append(collapse)
        panel.append(head)

        tabs = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=5)
        tabs.add_css_class("inspector-tabs")
        tabs.set_homogeneous(True)
        self.tab_control_btn = Gtk.Button(label=tr('控件属性'))
        self.tab_control_btn.add_css_class("tab-btn")
        self.tab_control_btn.set_hexpand(True)
        self.tab_control_btn.connect("clicked", lambda _b: self._show_inspector_tab("control"))
        self.tab_settings_btn = Gtk.Button(label=tr('布局设置'))
        self.tab_settings_btn.add_css_class("tab-btn")
        self.tab_settings_btn.set_hexpand(True)
        self.tab_settings_btn.connect("clicked", lambda _b: self._show_inspector_tab("settings"))
        self.tab_binding_btn = Gtk.Button(label=tr('按键选择'))
        self.tab_binding_btn.add_css_class("tab-btn")
        self.tab_binding_btn.set_hexpand(True)
        self.tab_binding_btn.connect("clicked", lambda _b: self._show_inspector_tab("binding"))
        tabs.append(self.tab_control_btn)
        tabs.append(self.tab_binding_btn)
        tabs.append(self.tab_settings_btn)
        panel.append(tabs)
        panel.append(Gtk.Separator())

        self.inspector_stack = Gtk.Stack()
        self.inspector_stack.set_vexpand(True)
        self.inspector_stack.set_hexpand(True)

        self.inspector_stack.set_hhomogeneous(False)
        self.binding_page = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
        self.binding_scroll = Gtk.ScrolledWindow()
        self.binding_scroll.set_overlay_scrolling(False)
        self.binding_scroll.set_policy(Gtk.PolicyType.AUTOMATIC, Gtk.PolicyType.AUTOMATIC)
        self.binding_scroll.set_child(self.binding_page)
        self.inspector_stack.add_named(self.binding_scroll, "binding")

        control_scroller = Gtk.ScrolledWindow()
        self.control_scroll = control_scroller
        control_scroller.set_overlay_scrolling(False)
        control_scroller.set_policy(Gtk.PolicyType.AUTOMATIC, Gtk.PolicyType.AUTOMATIC)
        control_scroller.set_vexpand(True)
        control_scroller.set_hexpand(True)
        self.control_page = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=9)
        self.control_page.set_margin_top(10)
        self.control_page.set_margin_bottom(12)
        self.control_page.set_margin_start(10)
        self.control_page.set_margin_end(10)
        control_scroller.set_child(self.control_page)
        self.inspector_stack.add_named(control_scroller, "control")

        settings_scroller = Gtk.ScrolledWindow()
        settings_scroller.set_overlay_scrolling(False)
        settings_scroller.set_policy(Gtk.PolicyType.NEVER, Gtk.PolicyType.AUTOMATIC)
        settings_scroller.set_vexpand(True)
        settings_scroller.set_hexpand(True)
        self.settings_page = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=9)
        self.settings_page.set_margin_top(10)
        self.settings_page.set_margin_bottom(12)
        self.settings_page.set_margin_start(10)
        self.settings_page.set_margin_end(10)
        settings_scroller.set_child(self.settings_page)
        self.inspector_stack.add_named(settings_scroller, "settings")

        panel.append(self.inspector_stack)
        return panel

    def _build_exit_button(self):
        self.exit_popover = Gtk.Popover()
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=7)
        box.set_margin_top(10)
        box.set_margin_bottom(10)
        box.set_margin_start(10)
        box.set_margin_end(10)
        box.set_size_request(252, -1)
        title = Gtk.Label(label=tr('退出编辑'))
        title.add_css_class("popover-title")
        title.set_halign(Gtk.Align.START)
        box.append(title)
        save = Gtk.Button(label=tr('保存并退出'))
        save.add_css_class("suggested-action")
        save.connect("clicked", self._on_exit_save_clicked)
        discard = Gtk.Button(label=tr('直接退出'))
        discard.add_css_class("danger-action")
        cancel = Gtk.Button(label=tr('取消'))
        cancel.connect("clicked", lambda _b: self.exit_popover.popdown())
        warning = Gtk.Label(label=tr('将放弃上次保存后的修改。确定直接退出吗？'),
                            wrap=True, max_width_chars=22, xalign=0)
        confirm = Gtk.Button(label=tr('确认直接退出'))
        confirm.add_css_class("danger-action")
        confirm.connect("clicked", self._on_exit_discard_clicked)

        def show_confirmation(active):
            title.set_label(tr('确认直接退出') if active else tr('退出编辑'))
            warning.set_visible(active)
            confirm.set_visible(active)
            save.set_visible(not active)
            discard.set_visible(not active)
            cancel.set_label(tr('继续编辑') if active else tr('取消'))
            if active:
                cancel.grab_focus()

        def on_discard_clicked(_button):
            if self._has_unsaved_changes():
                show_confirmation(True)
            else:
                self.exit_popover.popdown()
                self._discard_and_exit()

        discard.connect("clicked", on_discard_clicked)
        self.exit_popover.connect("show", lambda _p: show_confirmation(False))
        for widget in (warning, save, discard, cancel, confirm):
            box.append(widget)
        self.exit_popover.set_child(box)
        self.exit_popover.connect("show", self._on_exit_popover_show)

        button = Gtk.MenuButton(label=tr('退出编辑'))
        button.set_always_show_arrow(False)
        button.set_popover(self.exit_popover)
        button.add_css_class("exit-float")
        button.set_tooltip_text(tr('拖动可移动 · 点击保存或退出编辑'))
        self._exit_drag_gesture = Gtk.GestureDrag.new()
        self._exit_drag_gesture.set_button(1)
        self._exit_drag_gesture.set_propagation_phase(Gtk.PropagationPhase.CAPTURE)
        self._exit_drag_gesture.connect("drag-begin", self._on_exit_drag_begin)
        self._exit_drag_gesture.connect("drag-update", self._on_exit_drag_update)
        self._exit_drag_gesture.connect("drag-end", self._on_exit_drag_end)
        button.add_controller(self._exit_drag_gesture)
        return button

    def _build_toast(self):
        revealer = Gtk.Revealer()
        revealer.set_transition_type(Gtk.RevealerTransitionType.SLIDE_UP)
        revealer.set_transition_duration(170)
        box = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        box.add_css_class("toast")
        label = Gtk.Label(label="")
        label.set_wrap(True)
        label.set_max_width_chars(76)
        label.set_justify(Gtk.Justification.CENTER)
        box.append(label)
        revealer.set_child(box)
        revealer.set_reveal_child(False)
        return revealer, label, box

    # -------------------------------------------------------------- history/core
    def _snapshot(self):
        return json.dumps(self.layout, ensure_ascii=False, separators=(",", ":"), allow_nan=False)

    def _begin_edit_group(self, key, before=None):
        now = time.monotonic()
        if self._pending_before is not None:
            if key == self._pending_key and now - self._pending_time < 1.2:
                self._pending_time = now
                self._update_history_buttons()
                return
            self._finalize_pending()
        self._pending_before = before if before is not None else self._snapshot()
        self._pending_key = key
        self._pending_time = now
        self._update_history_buttons()

    def _finalize_pending(self, after=None):
        if self._pending_before is None:
            return False
        before = self._pending_before
        self._pending_before = None
        self._pending_key = None
        current = self._snapshot() if after is None else after
        self._baseline = current
        changed = current != before
        if changed:
            self.undo_stack.append(before)
            self.redo_stack.clear()
        self._update_history_buttons()
        return changed

    def _update_history_buttons(self):
        if not hasattr(self, "undo_btn"):
            return
        self.undo_btn.set_sensitive(bool(self.undo_stack) or self._pending_before is not None)
        self.redo_btn.set_sensitive(bool(self.redo_stack) and self._pending_before is None)

    def _restore_snapshot(self, snapshot):
        data = json.loads(snapshot)
        self.layout.clear()
        self.layout.update(data)
        self._baseline = self._snapshot()
        orientations = self.layout.get("orientations", {})
        if not isinstance(orientations.get(self.orientation_name), dict):
            valid = [n for n in ("landscape", "portrait") if isinstance(orientations.get(n), dict)]
            if valid:
                self.orientation_name = valid[0]
        orient = orientations.get(self.orientation_name, {})
        layers = orient.get("layers", []) if isinstance(orient, dict) else []
        if layers:
            self.layer_index = max(0, min(self.layer_index, len(layers) - 1))
        else:
            self.layer_index = 0
        selected_uuid = (self.selected_control or {}).get("uuid")
        self.selected_control = None
        if selected_uuid:
            for index, layer in enumerate(layers):
                match = next((c for c in layer["controls"] if c.get("uuid") == selected_uuid), None)
                if match is not None:
                    self.layer_index = index
                    self.selected_control = match
                    break
        self._refresh_all()
        self._build_settings_page()
        self._build_control_inspector()

    def _undo(self):
        self._finalize_pending()
        if not self.undo_stack:
            return
        current = self._snapshot()
        previous = self.undo_stack.pop()
        self.redo_stack.append(current)
        self._restore_snapshot(previous)
        self._show_message(tr('已撤销上一步操作'))

    def _redo(self):
        self._finalize_pending()
        if not self.redo_stack:
            return
        current = self._snapshot()
        next_state = self.redo_stack.pop()
        self.undo_stack.append(current)
        self._restore_snapshot(next_state)
        self._show_message(tr('已重做'))

    # ---------------------------------------------------------- refresh & state
    def _clamp_state(self):
        orientations = self.layout.get("orientations", {})
        if not isinstance(orientations, dict):
            orientations = {}
        if not isinstance(orientations.get(self.orientation_name), dict):
            valid = [n for n in ("landscape", "portrait") if isinstance(orientations.get(n), dict)]
            self.orientation_name = valid[0] if valid else "landscape"
        layers = orientations.get(self.orientation_name, {}).get("layers", [])
        if layers:
            self.layer_index = max(0, min(self.layer_index, len(layers) - 1))
        else:
            self.layer_index = 0
        if self.selected_control is not None:
            cid = self.selected_control.get("id") if isinstance(self.selected_control, dict) else None
            found = None
            if cid is not None and layers:
                for control in layers[self.layer_index].get("controls", []):
                    if isinstance(control, dict) and control.get("id") == cid:
                        found = control
                        break
            self.selected_control = found

    def _refresh_all(self):
        self._refreshing = True
        try:
            self._clamp_state()
            self._refresh_title()
            cid = self.selected_control.get("id") if self.selected_control else None
            self.canvas.set_context(self.layout, self.orientation_name, self.layer_index, selected_id=cid)
            self._refresh_orientation_buttons()
            self._refresh_layer_controls()
            self._update_history_buttons()
            self.canvas.refresh()
        finally:
            self._refreshing = False

    def _refresh_orientation_buttons(self):
        orientations = self.layout.get("orientations", {})
        for name, button in self.orient_buttons.items():
            exists = isinstance(orientations.get(name), dict)
            base = tr('横屏') if name == "landscape" else tr('竖屏')
            button.set_label(base if exists else "＋ " + base)
            if name == self.orientation_name:
                button.add_css_class("active")
            else:
                button.remove_css_class("active")

    def _refresh_layer_controls(self):
        self._position_actions()
        was = self._refreshing
        self._refreshing = True
        try:
            _clear_container(self.control_list)
            self._control_rows = []
            controls = self._orientation_controls()
            self.layer_count_label.set_text(trf('共 {0} 个', len(controls)))
            for control in controls:
                if not isinstance(control, dict):
                    continue
                row = Gtk.ListBoxRow()
                row.add_css_class("ctl-row")
                box = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=6)
                ctype = control.get("type", "button")
                dot = Gtk.Label(label="●")
                dot.add_css_class("dot-" + str(ctype))
                dot.set_valign(Gtk.Align.CENTER)
                cid = Gtk.Label(label=str(control.get("id", tr('未命名'))))
                cid.add_css_class("control-id")
                cid.set_hexpand(True)
                cid.set_halign(Gtk.Align.START)
                cid.set_ellipsize(3)
                label = control.get("label")
                tlabel = TYPE_LABELS.get(ctype, str(ctype))
                scene = {"camera": tr('仅相机'), "gui": tr('仅 GUI')}.get(control.get("visible_when"))
                meta_text = scene or tlabel
                if isinstance(label, str) and label:
                    meta_text += f" · {label}"
                meta = Gtk.Label(label=meta_text)
                meta.add_css_class("control-meta")
                meta.set_ellipsize(3)
                box.append(dot)
                box.append(cid)
                box.append(meta)
                row.set_child(box)
                self.control_list.append(row)
                self._control_rows.append(row)
                row.control = control
                if control is self.selected_control:
                    self.control_list.select_row(row)
        finally:
            self._refreshing = was

    # ------------------------------------------------------------- orientation
    def _on_orientation_clicked(self, name):
        orientations = self.layout.get("orientations", {})
        if isinstance(orientations.get(name), dict):
            self._switch_orientation(name)
        else:
            self._create_orientation(name)

    def _switch_orientation(self, name):
        if self._refreshing or name == self.orientation_name:
            return
        self._finalize_pending()
        orientations = self.layout.get("orientations", {})
        if not isinstance(orientations.get(name), dict):
            return
        self.orientation_name = name
        self.layer_index = 0
        self.selected_control = None
        self.canvas.set_selection(None, False)
        self._refresh_all()
        self._build_settings_page()
        self._build_control_inspector()

    def _new_uuid(self, used=None):
        while True:
            value = str(uuid.uuid4())
            if used is None or value not in used:
                return value

    def _create_orientation(self, name):
        orientations = self.layout.setdefault("orientations", {})
        if not isinstance(orientations, dict):
            orientations = {}
            self.layout["orientations"] = orientations
        if isinstance(orientations.get(name), dict):
            self._switch_orientation(name)
            return
        self._finalize_pending()
        source = self.canvas.get_orientation()
        clone = copy.deepcopy(source)
        clone["touch_rotation"] = 90 if name == "portrait" else 0
        used = set()
        for orient in orientations.values():
            if not isinstance(orient, dict):
                continue
            for layer in orient.get("layers", []):
                if isinstance(layer, dict):
                    if isinstance(layer.get("uuid"), str):
                        used.add(layer["uuid"])
                    for control in layer.get("controls", []):
                        if isinstance(control, dict) and isinstance(control.get("uuid"), str):
                            used.add(control["uuid"])
        self._begin_edit_group("create_orientation")
        for layer in clone.get("layers", []):
            if not isinstance(layer, dict):
                continue
            layer["uuid"] = self._new_uuid(used)
            used.add(layer["uuid"])
            for control in layer.get("controls", []):
                if isinstance(control, dict):
                    control["uuid"] = self._new_uuid(used)
                    used.add(control["uuid"])
        orientations[name] = clone
        self._finalize_pending()
        self.orientation_name = name
        self.layer_index = 0
        self.selected_control = None
        self.canvas.set_selection(None, False)
        self._refresh_all()
        self._build_settings_page()
        self._build_control_inspector()
        self._show_message(tr('已从当前方向复制创建') + (tr('竖屏') if name == "portrait" else tr('横屏')) + tr('布局'))

    def _on_control_row_activated(self, _listbox, row):
        if self._refreshing:
            return
        self._select_control(row.control)

    def _activate_owner(self, control):
        # Resolve by identity, since old layouts may reuse an ID across layers.
        if control is not None:
            for index, layer in enumerate(self.canvas.get_layers()):
                if any(item is control for item in layer["controls"]):
                    self.layer_index = self.canvas.layer_index = index
                    break

    # ---------------------------------------------------------------- controls
    def _orientation_controls(self):
        return self.canvas.all_controls()

    @staticmethod
    def _unused_id(prefix, used):
        # Both the layer and control buffers in v1 hold 63 UTF-8 bytes plus NUL.
        for n in range(1, 200):
            suffix = "" if n == 1 else "_" + str(n)
            stem = prefix.encode("utf-8")[:63 - len(suffix)].decode("utf-8", "ignore")
            key = stem + suffix
            if key not in used:
                return key
        raise ValueError(tr('无法生成唯一 ID'))

    def _unique_control_id(self, prefix):
        return self._unused_id(prefix, {c["id"] for c in self._orientation_controls()})

    def _conflicts(self, control, target):
        bind = control.get("bind", {})
        scene = target.get("visible_when")
        if scene in ("camera", "gui") and control.get("visible_when", "always") not in ("always", scene):
            return True
        return (bind.get("device"), bind.get("semantic")) in occupied_inputs(
            self.canvas.get_layers(), target, control.get("visible_when", "always"), control)

    def _unique_uuid(self):
        used = set()
        orientations = self.layout.get("orientations", {})
        if isinstance(orientations, dict):
            for orient in orientations.values():
                if not isinstance(orient, dict):
                    continue
                for layer in orient.get("layers", []):
                    if not isinstance(layer, dict):
                        continue
                    if isinstance(layer.get("uuid"), str):
                        used.add(layer["uuid"])
                    for c in layer.get("controls", []):
                        if isinstance(c, dict) and isinstance(c.get("uuid"), str):
                            used.add(c["uuid"])
        return self._new_uuid(used)

    def _default_bind(self, ctype):
        def bind(kind, backend, semantic):
            device = ensure_controller(self.layout, kind, backend)
            return {"device": device["id"], "semantic": semantic} if device else None

        if ctype == "touchpad":
            return bind("mouse", "touchpad-worker", "touchpad")
        if ctype == "button":
            return bind("keyboard", "uinput", "space")
        if ctype in ("joystick", "dpad"):
            pads = [c for c in self.layout["controllers"]
                    if c["type"] in ("xbox", "ps4", "ps5", "switch")
                    and not (c["backend"] == "usbip" and os.getenv("T2K_USBIP_DISABLED"))]
            if not pads:
                pad = ensure_controller(self.layout, "xbox", "uinput")
                if pad:
                    pads.append(pad)
            busy = occupied_inputs(self.canvas.get_layers(), self.canvas.get_layer())
            semantics = ("left_stick", "right_stick") if ctype == "joystick" else ("dpad",)
            for pad in pads:
                for semantic in semantics:
                    if (pad["id"], semantic) not in busy:
                        return {"device": pad["id"], "semantic": semantic}
            # A full pad must never silently turn an analog stick into WASD.
            if pads:
                pad = ensure_controller(self.layout, pads[0]["type"], pads[0]["backend"], extra_pad=True)
                if pad:
                    return {"device": pad["id"], "semantic": semantics[0]}
            return None
        if ctype in ("key_joystick", "key_dpad"):
            return bind("keyboard", "uinput", "wasd")
        return None

    def _top_right_slot(self, w, h):
        existing = self._orientation_controls()
        portrait = self.orientation_name == "portrait"
        ratio_x = 1.0 if portrait else 9.0 / 16.0
        ratio_y = 9.0 / 16.0 if portrait else 1.0
        w_ext, h_ext = w * ratio_x, h * ratio_y
        margin_x, margin_y = 0.012 * ratio_x, 0.012 * ratio_y
        gap_x = 0.012 * ratio_x
        for slot in range(8):
            cx = 1.0 - margin_x - w_ext - slot * (w_ext + gap_x)
            if cx < 0.01:
                break
            cy = margin_y
            overlap = False
            for other in existing:
                if not isinstance(other, dict):
                    continue
                orect = other.get("rect") if isinstance(other.get("rect"), dict) else {}
                try:
                    ox = float(orect.get("x", 0))
                    oy = float(orect.get("y", 0))
                    ow = float(orect.get("w", 0.1))
                    oh = float(orect.get("h", 0.1))
                except (TypeError, ValueError):
                    continue
                ow_ext = ow if portrait else ow * 9.0 / 16.0
                oh_ext = oh * 9.0 / 16.0 if portrait else oh
                if cx < ox + ow_ext and ox < cx + w_ext and cy < oy + oh_ext and oy < cy + h_ext:
                    overlap = True
                    break
            if not overlap:
                return round(cx, 5), round(cy, 5)
        return round(max(0.01, 1.0 - margin_x - w_ext), 5), round(margin_y, 5)

    def _make_new_control(self, ctype):
        requested = ctype
        if ctype == "toggle_gui":
            w, h = 0.128, 0.064
            cx, cy = self._top_right_slot(w, h)
            return {
                "id": self._unique_control_id("gui"),
                "uuid": self._unique_uuid(),
                "type": "button",
                "rect": {"x": cx, "y": cy, "w": w, "h": h},
                "label": "GUI",
                "action": "toggle_gui",
                "corners": 15,
                "draggable": False,
                "visible_when": "always",
                "text_align": "center",
                "bold": True,
                "italic": False,
            }
        ctype = ctype.removeprefix("key_")
        sizes = {
            "button": (0.12, 0.12),
            "joystick": (0.28, 0.28),
            "dpad": (0.16, 0.16),
            "touchpad": (0.24, 0.24),
        }
        labels = {
            "button": tr('按键'),
            "joystick": tr('移动'),
            "dpad": tr('方向键'),
            "touchpad": tr('触控板'),
        }
        prefixes = {
            "button": "button",
            "joystick": "joystick",
            "dpad": "dpad",
            "touchpad": "touchpad",
        }
        if ctype not in sizes:
            return None
        w, h = sizes[ctype]
        existing = self._orientation_controls()
        portrait = self.orientation_name == "portrait"
        x_ext = w if portrait else w * 9.0 / 16.0
        y_ext = h * 9.0 / 16.0 if portrait else h
        chosen = None
        for cx, cy in ((0.40, 0.42), (0.46, 0.46), (0.30, 0.30), (0.22, 0.22), (0.55, 0.55), (0.65, 0.65), (0.12, 0.12)):
            if cx + x_ext > 0.98:
                cx = max(0.01, 0.98 - x_ext)
            if cy + y_ext > 0.98:
                cy = max(0.01, 0.98 - y_ext)
            overlap = False
            for other in existing:
                if not isinstance(other, dict):
                    continue
                orect = other.get("rect") if isinstance(other.get("rect"), dict) else {}
                try:
                    ox = float(orect.get("x", 0))
                    oy = float(orect.get("y", 0))
                    ow = float(orect.get("w", 0.1))
                    oh = float(orect.get("h", 0.1))
                except (TypeError, ValueError):
                    continue
                ow_ext = ow if portrait else ow * 9.0 / 16.0
                oh_ext = oh * 9.0 / 16.0 if portrait else oh
                if cx < ox + ow_ext and ox < cx + x_ext and cy < oy + oh_ext and oy < cy + y_ext:
                    overlap = True
                    break
            if not overlap:
                chosen = (cx, cy)
                break
        if chosen is None:
            chosen = (0.4, 0.42)
        control = {
            "id": self._unique_control_id(prefixes[ctype]),
            "uuid": self._unique_uuid(),
            "type": ctype,
            "rect": {
                "x": round(chosen[0], 3),
                "y": round(chosen[1], 3),
                "w": w,
                "h": h,
            },
            "label": labels[ctype],
            "visible_when": "always",
            "text_align": "center",
            "bold": True,
            "italic": False,
        }
        bind = self._default_bind(requested)
        if bind:
            control["bind"] = bind
            if self._conflicts(control, self.canvas.get_layer()):
                self._show_message(tr('此场景已有同类输入，请调整显示条件'), error=True)
                return None
        else:
            self._show_message(tr('已达到布局设备数量上限'), error=True)
            return None
        if ctype == "button":
            control["auto_label"] = True
            sync_button_label(self.layout, control)
        return control

    def _add_control(self, ctype):
        self._finalize_pending()
        layers = self.canvas.get_layers()
        index = next((i for i, layer in enumerate(layers)
                      if layer.get("visible_when", "always") == "always"
                      and len(layer["controls"]) < 48), None)
        if len(self._orientation_controls()) >= 96 or (index is None and len(layers) >= 8):
            self._show_message(tr('当前方向的控件数量已达上限'), error=True)
            return
        before = self._snapshot()
        previous = self.canvas.layer_index
        if index is None:
            index = len(layers)
            layers.append({"id": self._unused_id("main", {l["id"] for l in layers}),
                           "uuid": self._unique_uuid(), "visible_when": "always", "controls": []})
        self.canvas.layer_index = index
        control = self._make_new_control(ctype)
        if control is None:
            self.canvas.layer_index = previous
            if self._snapshot() != before:
                self._restore_snapshot(before)
            return
        self._begin_edit_group("add_control", before=before)
        layers[index]["controls"].append(control)
        self._finalize_pending()
        self._select_control(control)
        self._set_panels_visible(True)
        self._show_inspector_tab("binding")
        if ctype in ("joystick", "dpad"):
            binding = control["bind"]
            name = {"left_stick": tr('左摇杆'), "right_stick": tr('右摇杆'), "dpad": tr('十字键')}[binding["semantic"]]
            self._show_message(trf('已添加{0} · {1}', name, binding['device']))
        elif ctype == "toggle_gui":
            self._show_message(trf('已添加 GUI 固定键 {0}', control['id']))
        else:
            self._show_message(trf('已添加 {0} 控件 {1}', TYPE_LABELS.get(control['type'], ctype), control['id']))

    def _duplicate_selected(self, other_scene=False):
        self._finalize_pending()
        source = self.selected_control
        if source is None:
            self._show_message(tr('请先选中一个控件'), error=True)
            return
        controls = self.canvas.get_controls()
        if len(controls) >= 48 or len(self._orientation_controls()) >= 96:
            self._show_message(tr('控件数量已达到布局上限'), error=True)
            return
        try:
            index = next(i for i, c in enumerate(controls) if c is source)
        except StopIteration:
            return
        clone = copy.deepcopy(source)
        base = str(source.get("id", "control"))
        clone["id"] = self._unique_control_id(base + "_copy")
        clone["uuid"] = self._unique_uuid()
        if other_scene:
            scene = source.get("visible_when", "always")
            if scene not in ("camera", "gui"):
                self._show_message(tr('请先将原控件设为「仅相机」或「仅 GUI」'), error=True)
                return
            clone["visible_when"] = "camera" if scene == "gui" else "gui"
        before = self._snapshot()
        if self._conflicts(clone, self.canvas.get_layer()):
            # A duplicate analog axis cannot share the same hardware slot.
            binding = clone.get("bind", {})
            source_pad = next((d for d in self.layout["controllers"]
                               if d["id"] == binding.get("device")), None)
            if (other_scene or binding.get("semantic") not in ("left_stick", "right_stick", "dpad")
                    or not source_pad):
                self._show_message(tr('同一场景不能重复占用此输入，请调整显示条件。'), error=True)
                return
            pad = ensure_controller(self.layout, source_pad["type"], source_pad["backend"], extra_pad=True)
            if not pad:
                self._show_message(tr('复制此控件需要另一个可用的虚拟手柄。'), error=True)
                return
            binding["device"] = pad["id"]
        if base == "menu" and source.get("type") in ("layer_switch", "layer_switch_button"):
            clone.setdefault("draggable", True)
        if not other_scene:
            rect = clone["rect"]
            xmax, ymax = self.canvas.position_limits(rect)
            for key, limit in (("x", xmax), ("y", ymax)):
                offset = 0.03 if rect[key] + 0.03 <= limit else -0.03
                rect[key] = round(max(0.0, min(limit, rect[key] + offset)), 6)
        self._begin_edit_group("duplicate_control", before=before)
        controls.insert(index + 1, clone)
        self._finalize_pending()
        self._select_control(clone)
        if other_scene and self.canvas.preview and self.canvas.preview_scene != clone["visible_when"]:
            self._switch_preview_scene()
        target = clone.get("bind", {}).get("device")
        suffix = f" · {target}" if target and target != source["bind"]["device"] else ""
        self._show_message(trf('已复制为 {0}{1}', clone['id'], suffix))

    def _delete_selected(self):
        self._finalize_pending()
        control = self.selected_control
        if control is None:
            self._show_message(tr('请先选中一个控件'), error=True)
            return
        controls = self.canvas.get_controls()
        try:
            index = next(i for i, c in enumerate(controls) if c is control)
        except StopIteration:
            self.selected_control = None
            self._build_control_inspector()
            return
        cid = control.get("id", "")
        self._begin_edit_group("delete_control")
        controls.pop(index)
        sync_controllers(self.layout)
        self._finalize_pending()
        self.selected_control = None
        self.canvas.set_selection(None, False)
        self._refresh_layer_controls()
        self._build_control_inspector()
        self._show_message(trf('已删除控件 {0}，可按 Ctrl+Z 撤销', cid))

    # ----------------------------------------------------------- canvas bridge
    def _on_canvas_select(self, control):
        self._finalize_pending()
        self._activate_owner(control)
        self.selected_control = control if isinstance(control, dict) else None
        self._refresh_layer_controls()
        if self.selected_control is not None:
            self._show_inspector_tab("control")
        self._build_control_inspector()

    def _on_begin_edit(self, key):
        self._begin_edit_group(key)

    def _on_end_edit(self):
        self._finalize_pending()

    def _on_canvas_live(self, control):
        self.selected_control = control
        self._sync_geometry_widgets(control)
        self._update_history_buttons()

    def _on_canvas_commit(self, control):
        self.selected_control = control
        self._sync_geometry_widgets(control)
        self.canvas.refresh()

    def _select_control(self, control, open_tab=True):
        self._finalize_pending()
        self._activate_owner(control)
        self.selected_control = control if isinstance(control, dict) else None
        cid = self.selected_control.get("id") if self.selected_control else None
        self.canvas.set_selection(cid, notify=False)
        self._refresh_layer_controls()
        if control is not None and open_tab:
            self._show_inspector_tab("control")
        self._build_control_inspector()

    # ---------------------------------------------------------------- inspector
    def _show_inspector_tab(self, name):
        if name not in ("control", "binding", "settings") or (name == "binding" and self.selected_control is None):
            name = "control"
        previous = getattr(self, "_current_tab", None)
        if previous != name:
            self._finalize_pending()
        self._current_tab = name
        if previous == "settings" and name != previous and self.canvas.get_selected_control() is not None:
            self._build_control_inspector()
        # Expand only the overlay, so a wider keyboard never changes canvas coordinates.
        if self.in_game:
            self._fit_panels()
        if hasattr(self, "inspector_stack"):
            self.inspector_stack.set_visible_child_name(name)
        if hasattr(self, "tab_control_btn"):
            for btn, active in (
                (self.tab_control_btn, name == "control"),
                (self.tab_binding_btn, name == "binding"),
                (self.tab_settings_btn, name == "settings"),
            ):
                if active:
                    btn.add_css_class("active")
                else:
                    btn.remove_css_class("active")

    def _section_card(self, title, subtitle=None):
        card = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=6)
        card.add_css_class("section-card")
        title_label = Gtk.Label(label=title)
        title_label.add_css_class("section-title")
        title_label.set_halign(Gtk.Align.START)
        card.append(title_label)
        if subtitle:
            sub = Gtk.Label(label=subtitle)
            sub.add_css_class("section-sub")
            sub.set_halign(Gtk.Align.START)
            sub.set_wrap(True)
            sub.set_max_width_chars(40)
            card.append(sub)
        return card

    def _build_language_card(self):
        card = self._section_card(tr('界面语言'))
        combo = Gtk.ComboBoxText()
        combo.set_hexpand(True)
        combo.append("auto", tr('跟随系统'))
        for code in available_locales():
            combo.append(code, LANGUAGE_NAMES.get(code, code))
        combo.set_active_id(get_language_preference())

        def apply_language(value):
            try:
                save_language_preference(value)
                if self._on_language_change is not None:
                    self._on_language_change(self, value)
                    return GLib.SOURCE_REMOVE
                set_language()
                self._show_message(trf('界面语言已切换为 {0}',
                                       LANGUAGE_NAMES.get(get_language(), get_language())))
            except (OSError, ValueError) as exc:
                self._show_message(str(exc), error=True)
            return GLib.SOURCE_REMOVE

        def on_language_changed(ctrl):
            if self._syncing:
                return
            value = ctrl.get_active_id()
            if not value:
                return
            # Rebuild the window after the combo signal returns.
            GLib.idle_add(apply_language, value)

        combo.connect("changed", on_language_changed)
        card.append(combo)
        return card

    def _build_settings_page(self):
        _clear_container(self.settings_page)
        self.settings_page.append(self._template_menu())
        self.settings_page.append(self._build_language_card())
        if self.in_game:
            warning = Gtk.Label(
                label=tr('保存并退出编辑后，按布局中的绑定自动连接所需设备。')
            )
            warning.add_css_class("inspector-hint")
            warning.set_halign(Gtk.Align.START)
            warning.set_wrap(True)
            warning.set_max_width_chars(40)
            self.settings_page.append(warning)
        try:
            widget = settings_panel(self.layout, self._on_panel_changed)
            if widget is not None:
                self.settings_page.append(widget)
        except Exception as exc:
            traceback.print_exc()
            err = Gtk.Label(label=trf('设置面板加载失败：{0}', exc))
            err.add_css_class("error-label")
            err.set_wrap(True)
            err.set_max_width_chars(40)
            self.settings_page.append(err)

    def _build_control_inspector(self):
        if not hasattr(self, "control_page"):
            return
        _clear_container(self.control_page)
        _clear_container(self.binding_page)
        for scroller in (self.control_scroll, self.binding_scroll):
            scroller.get_vadjustment().set_value(0)
            scroller.get_hadjustment().set_value(0)
        self._geom_widgets = {}
        self._option_switches = {}
        self._repeat_spin = None
        control = self.canvas.get_selected_control()
        self.tab_binding_btn.set_sensitive(control is not None)
        if control is None:
            if getattr(self, "_current_tab", "") == "binding":
                self._show_inspector_tab("control")
            self.selected_control = None
            empty = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
            empty.set_margin_top(24)
            title = Gtk.Label(label=tr('未选中控件'))
            title.add_css_class("section-title")
            tip = Gtk.Label(label=tr('点击画布中的控件，或用左侧列表选择。拖动控件可移动，拖动八向手柄可缩放。'))
            tip.add_css_class("inspector-hint")
            tip.set_wrap(True)
            tip.set_max_width_chars(36)
            tip.set_justify(Gtk.Justification.CENTER)
            empty.append(title)
            empty.append(tip)
            add_hint = Gtk.Label(label=tr('使用「＋ 控件」添加新控件。'))
            add_hint.add_css_class("muted-label")
            add_hint.set_wrap(True)
            add_hint.set_max_width_chars(36)
            add_hint.set_justify(Gtk.Justification.CENTER)
            empty.append(add_hint)
            self.control_page.append(empty)
            return
        self.selected_control = control
        ctype = control.get("type", "button")
        cid = control.get("id", tr('未命名'))

        head = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        head.set_margin_bottom(2)
        head_text = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=1)
        head_text.set_hexpand(True)
        htitle = Gtk.Label(label=str(cid))
        htitle.set_ellipsize(3)
        htitle.set_tooltip_text(str(cid))
        htitle.add_css_class("section-title")
        htitle.set_halign(Gtk.Align.START)
        hsub = Gtk.Label(label=trf('{0}  ·  快速属性', TYPE_LABELS.get(ctype, ctype)))
        hsub.add_css_class("section-sub")
        hsub.set_halign(Gtk.Align.START)
        head_text.append(htitle)
        head_text.append(hsub)
        head.append(head_text)
        go = self._tool_button(tr('选择目标层') if ctype in ("layer_switch_button", "layer_switch") else tr('按键选择'),
                               tr('打开可视按键选择页'), lambda: self._show_inspector_tab("binding"),
                               css_class="suggested-action")
        head.append(go)
        self.control_page.append(head)
        self._build_geometry_card(control)
        details = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=6)
        try:
            widget = binding_panel(self.layout, control, self._on_panel_changed, properties=details)
            self.binding_page.append(widget)
        except Exception as exc:
            traceback.print_exc()
            err = Gtk.Label(label=trf('绑定面板加载失败：{0}', exc))
            err.add_css_class("error-label")
            err.set_wrap(True)
            self.binding_page.append(err)
        # Keep labels and visibility near the position sliders, tuning last.
        first = details.get_first_child()
        if first:
            details.remove(first)
            self.control_page.append(first)
        if ctype in ("button", "layer_switch_button", "layer_switch"):
            self._build_style_card(control)
        self.control_page.append(details)
        self._build_control_organizer(control)

    def _build_control_organizer(self, control):
        card = self._section_card(tr('控件顺序与标识'))

        def reorder(front):
            controls = self.canvas.get_controls()
            self._begin_edit_group("reorder")
            controls.remove(control)
            controls.insert(len(controls) if front else 0, control)
            self._finalize_pending()
            self._refresh_layer_controls()
            self.canvas.refresh()

        order = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=4)
        order.set_homogeneous(True)
        order.append(self._tool_button(tr('置顶'), tr('在本层优先接收触摸'), lambda: reorder(True)))
        order.append(self._tool_button(tr('置底'), tr('在本层最后接收触摸'), lambda: reorder(False)))
        card.append(order)
        card.append(self._tool_button(tr('原位复制到另一场景'), tr('在仅相机和仅 GUI 之间复制'),
                                      lambda: self._duplicate_selected(other_scene=True)))
        entry = Gtk.Entry()
        entry.set_text(control["id"])

        def rename():
            value = entry.get_text().strip()
            if value == control["id"]:
                return
            if not value or _byte_len(value) > 63 or any(c["id"] == value for c in self._orientation_controls()):
                self._show_message(tr('ID 需在当前方向内唯一，长度为 1 至 63 字节'), error=True)
                return
            self._begin_edit_group("rename_control")
            if control.get("type") in ("layer_switch", "layer_switch_button"):
                control.setdefault("draggable", control["id"] == "menu")
            control["id"] = value
            self._finalize_pending()
            self._select_control(control)

        entry.connect("activate", lambda _e: rename())
        row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=4)
        entry.set_hexpand(True)
        row.append(entry)
        row.append(self._tool_button(tr('更新 ID'), tr('修改当前控件 ID'), rename))
        card.append(row)
        identifier = Gtk.Label(label="UUID  " + control["uuid"], xalign=0)
        identifier.set_wrap(True)
        identifier.set_wrap_mode(2)  # Pango.WrapMode.WORD_CHAR
        identifier.set_selectable(True)
        identifier.add_css_class("control-meta")
        card.append(identifier)

        self.control_page.append(card)

    def _build_geometry_card(self, control):
        rect = control.get("rect") if isinstance(control.get("rect"), dict) else {}
        defaults = {"x": (0.1, 0.0, 0.999), "y": (0.1, 0.0, 0.999), "w": (0.12, 0.01, 1.5), "h": (0.12, 0.01, 1.5)}
        card = self._section_card(
            tr('位置与尺寸'),
            tr('XY 相对屏幕，宽高相对短边。画布标注像素坐标，拖动边框调整大小。'),
        )
        self._geom_widgets = {}
        for key, title, lo_hi in (
            ("x", "X", (0.0, 0.999)),
            ("y", "Y", (0.0, 0.999)),
            ("w", tr('宽'), (0.01, 1.5)),
            ("h", tr('高'), (0.01, 1.5)),
        ):
            default, _lo, _hi = defaults[key]
            raw = rect.get(key)
            try:
                value = float(raw) if raw is not None else default
            except (TypeError, ValueError):
                value = default
            if not math.isfinite(value):
                value = default
            lo, hi = lo_hi
            value = max(lo, min(hi, value))
            row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=7)
            name = Gtk.Label(label=title)
            name.set_size_request(30, -1)
            name.set_halign(Gtk.Align.START)
            name.add_css_class("muted-label")
            scale = Gtk.Scale.new_with_range(Gtk.Orientation.HORIZONTAL, lo, hi, 0.001)
            scale.set_draw_value(False)
            scale.set_hexpand(True)
            scale.set_digits(3)
            scale.set_value(value)
            scale.set_tooltip_text(f"{title} ({key})")
            if self.in_game:
                # Observe releases even if GtkScale claims the drag. Never
                # consume an event or replace the scale's own gestures.
                events = Gtk.EventControllerLegacy()
                events.set_propagation_phase(Gtk.PropagationPhase.CAPTURE)
                events.connect("event", self._geometry_event, scale)
                scale.add_controller(events)
                scale.connect("unmap", self._finish_geometry_preview)
            amount = Gtk.SpinButton.new_with_range(lo, hi, 0.001)
            amount.set_digits(3)
            amount.set_numeric(True)
            amount.set_width_chars(5)
            amount.set_adjustment(scale.get_adjustment())
            key_group = "geom:%s:%s" % (control.get("id"), key)

            def on_change_value(_scale, _scroll_type, _new_value, kg=key_group):
                if self._syncing:
                    return False
                self._begin_edit_group(kg)
                return False

            def on_value_changed(sc, k=key, lo_v=lo, hi_v=hi, kg=key_group):
                if self._syncing:
                    return
                raw_val = sc.get_value()
                new_val = max(lo_v, min(hi_v, float(raw_val)))
                self._begin_edit_group(kg)
                out = control.setdefault("rect", {})
                if not isinstance(out, dict):
                    out = {}
                    control["rect"] = out
                rounded = round(new_val, 4)
                if out.get(k) == rounded:
                    return
                out[k] = rounded
                self._position_actions()
                self._baseline = self._snapshot()
                self.canvas.refresh()
                self._update_history_buttons()

            scale.connect("change-value", on_change_value)
            scale.connect("value-changed", on_value_changed)
            row.append(name)
            row.append(scale)
            row.append(amount)
            card.append(row)
            self._geom_widgets[key] = scale

        def align(key, fraction):
            self._finalize_pending()
            limits = self.canvas.position_limits(control["rect"])
            self._begin_edit_group("align")
            control["rect"][key] = round(limits[0 if key == "x" else 1] * fraction, 6)
            self._finalize_pending()
            self._sync_geometry_widgets(control)
            self.canvas.refresh()

        grid = Gtk.Grid(column_spacing=4, row_spacing=4, column_homogeneous=True)
        for row, (key, titles) in enumerate((("x", (tr('靠左'), tr('水平居中'), tr('靠右'))),
                                             ("y", (tr('靠上'), tr('垂直居中'), tr('靠下'))))):
            for col, title in enumerate(titles):
                grid.attach(self._tool_button(title, title, lambda k=key, f=col / 2: align(k, f)), col, row, 1, 1)
        card.append(grid)
        self.control_page.append(card)

    def _switch_row(self, title, subtitle, active, on_change, sensitive=True):
        row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        text_box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=1)
        text_box.set_hexpand(True)
        name = Gtk.Label(label=title)
        name.set_halign(Gtk.Align.START)
        text_box.append(name)
        if subtitle:
            hint = Gtk.Label(label=subtitle)
            hint.add_css_class("control-meta")
            hint.set_halign(Gtk.Align.START)
            hint.set_wrap(True)
            hint.set_max_width_chars(30)
            text_box.append(hint)
        switch = Gtk.Switch()
        switch.set_active(bool(active))
        switch.set_valign(Gtk.Align.CENTER)
        switch.set_sensitive(bool(sensitive))
        switch.connect("notify::active", lambda sw, _pspec: on_change(bool(sw.get_active())))
        row.append(text_box)
        row.append(switch)
        return row, switch

    def _build_style_card(self, control):
        card = self._section_card(tr('外观与行为'), tr('样式和触发方式可分别设置。'))
        align_row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        align_label = Gtk.Label(label=tr('文字对齐'))
        align_label.add_css_class("muted-label")
        align_label.set_size_request(78, -1)
        align_label.set_halign(Gtk.Align.START)
        align_combo = Gtk.ComboBoxText()
        align_combo.set_hexpand(True)
        align_combo.append("left", tr('左对齐'))
        align_combo.append("center", tr('居中'))
        align_combo.append("right", tr('右对齐'))
        align_value = control.get("text_align", "center")
        if align_value not in ("left", "center", "right"):
            align_value = "center"
        align_combo.set_active_id(align_value)

        def on_align_changed(combo, ctrl=control):
            if self._syncing:
                return
            value = combo.get_active_id()
            if value not in ("left", "center", "right"):
                return
            if ctrl.get("text_align") == value:
                return
            self._begin_edit_group("text_align:" + str(ctrl.get("id")))
            ctrl["text_align"] = value
            self._finalize_pending()
            self.canvas.refresh()

        align_combo.connect("changed", on_align_changed)
        align_row.append(align_label)
        align_row.append(align_combo)
        card.append(align_row)

        for key, title, hint in (
            ("bold", tr('粗体'), tr('加粗标签文字')),
            ("italic", tr('斜体'), tr('可与粗体叠加')),
            ("toggle", tr('可开关'), tr('点一下保持按下，再点一下释放。与带动鼠标、连发互斥')),
            ("follow_mouse", tr('带动鼠标'), tr('按住鼠标键并随手指移动。与可开关、连发互斥')),
            ("swipe", tr('滑动触发'), tr('滑动超过阈值时触发。与可拖动互斥')),
            ("draggable", tr('可拖动'), tr('在游戏中移动切层键。与滑动触发互斥')),
        ):
            row, switch = self._switch_row(
                title, hint, bool(control.get(key, key == "bold")),
                lambda value, k=key: self._on_option_switch(k, value),
            )
            card.append(row)
            self._option_switches[key] = switch

        repeat_row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        repeat_text = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=1)
        repeat_text.set_hexpand(True)
        rlabel = Gtk.Label(label=tr('按住连发间隔'))
        rlabel.set_halign(Gtk.Align.START)
        rhint = self._repeat_hint = Gtk.Label()
        rhint.add_css_class("control-meta")
        rhint.set_halign(Gtk.Align.START)
        rhint.set_wrap(True)
        rhint.set_max_width_chars(30)
        repeat_text.append(rlabel)
        repeat_text.append(rhint)
        try:
            repeat_val = int(control.get("repeat_ms", 0) or 0)
        except (TypeError, ValueError):
            repeat_val = 0
        repeat_val = max(0, min(2000, repeat_val))
        spin = Gtk.SpinButton.new_with_range(0, 2000, 50)
        spin.set_digits(0)
        spin.set_numeric(True)
        spin.set_value(repeat_val)
        spin.set_valign(Gtk.Align.CENTER)

        def on_repeat_changed(sp, ctrl=control):
            if self._syncing:
                return
            if not _action_options(ctrl)["repeat_ms"][1]:
                self._sync_action_options(ctrl)
                return
            val = int(round(sp.get_value()))
            if val != 0 and val < 50:
                val = 50
                self._syncing = True
                sp.set_value(val)
                self._syncing = False
            elif val > 2000:
                val = 2000
                self._syncing = True
                sp.set_value(val)
                self._syncing = False
            if ctrl.get("repeat_ms") == val:
                return
            self._begin_edit_group("repeat_ms:" + str(ctrl.get("id")))
            ctrl["repeat_ms"] = val
            self._sync_action_options(ctrl)
            self._finalize_pending()
            self.canvas.refresh()

        self._wheel_modes = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=5)
        self._wheel_modes.set_homogeneous(True)
        self._wheel_once = self._tool_button(tr('单次滚动'), tr('长按也只滚动一次'), lambda: spin.set_value(0))
        self._wheel_repeat = self._tool_button(tr('持续滚动'), tr('长按按间隔滚动，默认 100 毫秒'),
                                               lambda: spin.set_value(spin.get_value() or 100))
        self._wheel_modes.append(self._wheel_once)
        self._wheel_modes.append(self._wheel_repeat)
        card.append(self._wheel_modes)
        self._repeat_spin = spin
        spin.connect("value-changed", on_repeat_changed)
        self._sync_action_options(control)
        repeat_row.append(repeat_text)
        repeat_row.append(spin)
        card.append(repeat_row)

        sep2 = Gtk.Separator()
        card.append(sep2)

        corners_box = self._section_card(tr('按键圆角'))
        fixed_gui = control.get("action") == "toggle_gui"
        corner_switches = []

        def sync_corners():
            if fixed_gui:
                return
            mask = control.get("corners")
            bits = 15 if mask is None else int(mask) & 15
            self._syncing = True
            try:
                for switch, bit in corner_switches:
                    switch.set_active(bool(bits & bit))
            finally:
                self._syncing = False

        def apply_corners():
            if self._syncing or fixed_gui:
                return
            mask = sum(bit for switch, bit in corner_switches if switch.get_active())
            self._begin_edit_group("corners:" + str(control.get("id")))
            control["corners"] = mask
            self._finalize_pending()
            sync_corners()
            self.canvas.refresh()

        if fixed_gui:
            control["corners"] = 15
            note = Gtk.Label(label=tr('固定键：四圆角不可更改'), xalign=0, wrap=True)
            note.add_css_class("control-meta")
            corners_box.append(note)
        else:
            for text, bit in ((tr('左上'), 1), (tr('左下'), 8), (tr('右上'), 2), (tr('右下'), 4)):
                row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
                label = Gtk.Label(label=text)
                label.set_hexpand(True)
                label.set_halign(Gtk.Align.START)
                switch = Gtk.Switch()
                switch.set_halign(Gtk.Align.END)
                row.append(label)
                row.append(switch)
                corner_switches.append((switch, bit))
                switch.connect("notify::active", lambda _s, _p: apply_corners())
                corners_box.append(row)
        sync_corners()
        self.control_page.insert_child_after(corners_box, self.control_page.get_first_child())
        rotation = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=5)
        angle = Gtk.Label(label=f"{control.get('text_rotation', 0)}°")
        angle.set_hexpand(True)

        def turn(clockwise):
            self._begin_edit_group("rotate")
            self.canvas.rotate_button(control, clockwise)
            self._finalize_pending()
            self._sync_geometry_widgets(control)
            angle.set_text(f"{control.get('text_rotation', 0)}°")
            sync_corners()

        rotation.append(self._tool_button(tr('左转 90°'), tr('逆时针旋转按键'), lambda: turn(False)))
        rotation.append(angle)
        rotation.append(self._tool_button(tr('右转 90°'), tr('顺时针旋转按键'), lambda: turn(True)))
        card.append(rotation)
        self.control_page.append(card)

    def _sync_action_options(self, control):
        if self._repeat_spin is None:
            return
        semantic = (control.get("bind") or {}).get("semantic")
        options = _action_options(control)
        repeat, repeat_ok = options.pop("repeat_ms")
        wheel = semantic in ("wheel_up", "wheel_down") and control.get("type") == "button"
        previous = self._syncing
        self._syncing = True
        try:
            self._wheel_modes.set_visible(wheel)
            self._repeat_hint.set_text(
                tr('0 只滚一格，50–2000 毫秒为持续滚动间隔') if wheel else
                tr('与可开关、带动鼠标互斥') if not repeat_ok else
                tr('0 按住到抬手，50–2000 毫秒为连发间隔'))
            for preset, active in ((self._wheel_once, not repeat), (self._wheel_repeat, bool(repeat))):
                if active:
                    preset.add_css_class("suggested-action")
                else:
                    preset.remove_css_class("suggested-action")
            self._repeat_spin.set_value(repeat)
            self._repeat_spin.set_sensitive(repeat_ok)
            for key, (value, enabled) in options.items():
                switch = self._option_switches[key]
                switch.set_active(value)
                switch.set_sensitive(enabled)
        finally:
            self._syncing = previous

    def _on_option_switch(self, key, value):
        if self._syncing:
            return False
        control = self.canvas.get_selected_control()
        if control is None:
            return False
        option = _action_options(control).get(key)
        if option and not option[1]:
            self._sync_action_options(control)
            return False
        self._begin_edit_group("opt:" + key + ":" + str(control.get("id")))
        control[key] = bool(value)
        self._sync_action_options(control)
        self._finalize_pending()
        self.canvas.refresh()
        return True

    def _sync_geometry_widgets(self, control):
        self._position_actions()
        if not self._geom_widgets or control is None:
            return
        rect = control.get("rect") if isinstance(control.get("rect"), dict) else {}
        self._syncing = True
        try:
            for key, scale in self._geom_widgets.items():
                default = 0.1 if key in "xy" else 0.12
                try:
                    value = float(rect.get(key, default))
                    if not math.isfinite(value):
                        value = default
                except (TypeError, ValueError):
                    value = default
                scale.set_value(value)
        finally:
            self._syncing = False

    def _on_panel_changed(self):
        """Panels mutate the dict in place and then call this no-arg callback."""
        self._refresh_title()
        selected = self.canvas.get_selected_control()
        if selected:
            sync_controllers(self.layout)
            sync_button_label(self.layout, selected)
        # The panel callback runs after mutation. Keep the previous snapshot as
        # the boundary, so a key choice cannot get merged with a slider drag.
        focus = self.get_focus()
        typing = isinstance(focus, (Gtk.Editable, Gtk.Scale))
        group = ("panel", focus) if typing else None
        if self._pending_before is not None and (
            not typing or self._pending_key != group or time.monotonic() - self._pending_time >= 1.2
        ):
            self._finalize_pending(after=self._baseline)
        self._begin_edit_group(group, before=self._baseline)
        self.canvas.refresh()
        self._refresh_layer_controls()
        control = self.canvas.get_selected_control()
        if control is not None:
            self.selected_control = control
            self._sync_geometry_widgets(control)
            self._sync_action_options(control)
        if typing:
            self._baseline = self._snapshot()
        else:
            self._finalize_pending()

    # ------------------------------------------------------------- panels / view
    def _set_panels_visible(self, visible, update_button=True):
        self.layers_panel.set_visible(bool(visible) and (not self.in_game or self.root_overlay.get_width() >= 680))
        self.inspector_panel.set_visible(bool(visible))
        if self._refreshing:
            return
        self._refreshing = True
        try:
            if update_button and self.panels_btn.get_active() != bool(visible):
                self.panels_btn.set_active(bool(visible))
        finally:
            self._refreshing = False

    def _on_panels_toggled(self, button):
        if self._refreshing:
            return
        self._set_panels_visible(button.get_active(), update_button=False)

    def _grid_button(self):
        button = Gtk.MenuButton(label=tr('网格'))
        button.add_css_class("compact")
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
        for side in ("top", "bottom", "start", "end"):
            getattr(box, "set_margin_" + side)(12)
        switches = []
        for label, active in ((tr('网格线'), self.canvas.grid_visible),
                              (tr('网格吸附'), self.canvas.grid_snap),
                              (tr('对齐屏幕和其他控件'), self.canvas.snap_enabled)):
            check = Gtk.CheckButton(label=label)
            check.set_active(active)
            switches.append(check)
            box.append(check)
        row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=10)
        row.append(Gtk.Label(label=tr('网格密度（每轴格数）')))
        density = Gtk.SpinButton.new_with_range(4, 100, 1)
        density.set_numeric(True)
        density.set_value(self.canvas.grid_divisions)
        row.append(density)
        box.append(row)

        def changed(_widget):
            self.canvas.set_grid(switches[0].get_active(), switches[1].get_active(),
                                 density.get_value_as_int(), switches[2].get_active())

        for check in switches:
            check.connect("toggled", changed)
        density.connect("value-changed", changed)
        popover = Gtk.Popover()
        popover.set_child(box)
        button.set_popover(popover)
        return button

    def _switch_preview_scene(self):
        self.canvas.preview_scene = "gui" if self.canvas.preview_scene == "camera" else "camera"
        self.scene_btn.set_label(tr('相机') if self.canvas.preview_scene == "camera" else "GUI")
        self.canvas.refresh()

    def _choose_background(self):
        orientation = self.orientation_name
        if orientation in self.canvas.backgrounds:
            self.canvas.backgrounds.pop(orientation)
            self.canvas.refresh()
            return

        def chosen(path):
            if not path:
                return
            try:
                with open(path, "rb") as stream:
                    header = stream.read(24)
                    width = int.from_bytes(header[16:20], "big")
                    height = int.from_bytes(header[20:24], "big")
                    if header[:8] != b"\x89PNG\r\n\x1a\n" or not width or not height:
                        raise ValueError(tr('请选择 PNG 格式截图'))
                    if width * height > 33554432:
                        raise ValueError(tr('截图超过 3200 万像素，请缩小后再加载'))
                    if (width < height) != (orientation == "portrait"):
                        raise ValueError(tr('请切换到与截图方向一致的布局'))
                    stream.seek(0)
                    image = cairo.ImageSurface.create_from_png(stream)
            except (OSError, ValueError, cairo.Error) as exc:
                self._show_message(trf('无法加载底图：{0}', exc), error=True)
                return
            self.canvas.backgrounds[orientation] = image
            self.canvas.refresh()
            self._show_message(tr('底图只在本次编辑中显示，再点「底图」可清除'))

        _file_dialog_pick(self, tr('选择 PNG 截图'), False, chosen)

    def _geometry_event(self, _controller, event, scale):
        event_type = event.get_event_type()
        if event_type in (Gdk.EventType.BUTTON_PRESS, Gdk.EventType.TOUCH_BEGIN):
            self._geometry_drag = scale
            self._update_panel_opacity()
        elif event_type in (Gdk.EventType.BUTTON_RELEASE, Gdk.EventType.TOUCH_END,
                            Gdk.EventType.TOUCH_CANCEL, Gdk.EventType.GRAB_BROKEN):
            self._finish_geometry_preview(scale)
        return False

    def _finish_geometry_preview(self, scale):
        if self._geometry_drag is scale:
            self._geometry_drag = None
            self._update_panel_opacity()

    def _update_panel_opacity(self):
        dim = self.in_game and (self._geometry_drag is not None or self.preview_btn.get_active())
        for widget in (self.topbar, self.layers_panel, self.inspector_panel):
            widget.set_opacity(0.30 if dim else 1.0)
        self._position_actions()

    def _on_preview_toggled(self, button):
        active = bool(button.get_active())
        self._finalize_pending()
        self.canvas.set_preview(active)
        self.scene_btn.set_visible(active)
        if active:
            selected = self.canvas.get_selected_control()
            scene = self.canvas.get_layer().get("visible_when")
            if scene not in ("camera", "gui"):
                scene = selected.get("visible_when") if selected else None
            if scene in ("camera", "gui"):
                self.canvas.preview_scene = scene
            self.scene_btn.set_label(tr('相机') if self.canvas.preview_scene == "camera" else "GUI")
        self._update_panel_opacity()
        button.set_label(tr('退出预览') if active else tr('预览'))

    # --------------------------------------------------------------- exit / save
    def _on_exit_popover_show(self, _popover):
        if self._exit_dragged:
            GLib.idle_add(self._close_exit_popover_after_drag)

    def _close_exit_popover_after_drag(self):
        if self._exit_dragged:
            self.exit_popover.popdown()
        return False

    def _ensure_exit_anchored(self):
        if not self._exit_anchored:
            x, y = 40.0, 40.0
            try:
                result = self.exit_widget.compute_bounds(self.root_overlay)
                if isinstance(result, tuple) and len(result) == 2:
                    ok, bounds = result
                    if ok:
                        x, y = bounds.get_x(), bounds.get_y()
                elif result is not None and hasattr(result, "get_x"):
                    x, y = result.get_x(), result.get_y()
            except Exception:
                pass
            self.exit_widget.set_halign(Gtk.Align.START)
            self.exit_widget.set_valign(Gtk.Align.START)
            self.exit_widget.set_margin_start(max(0, int(round(x))))
            self.exit_widget.set_margin_top(max(0, int(round(y))))
            self._exit_anchored = True
        return self.exit_widget.get_margin_start(), self.exit_widget.get_margin_top()

    def _on_exit_drag_begin(self, _gesture, _start_x, _start_y):
        self._exit_dragging = True
        self._exit_dragged = False
        self._exit_drag_origin = self._ensure_exit_anchored()

    def _on_exit_drag_update(self, _gesture, offset_x, offset_y):
        if not self._exit_dragging:
            return
        if abs(offset_x) + abs(offset_y) > 3.0:
            self._exit_dragged = True
            self.exit_popover.popdown()
        if not self._exit_dragged:
            return
        width = max(120, self.root_overlay.get_width())
        height = max(80, self.root_overlay.get_height())
        bw = max(40, self.exit_widget.get_width())
        bh = max(36, self.exit_widget.get_height())
        nx = max(6.0, min(self._exit_drag_origin[0] + offset_x, max(6.0, width - bw - 6.0)))
        ny = max(6.0, min(self._exit_drag_origin[1] + offset_y, max(6.0, height - bh - 6.0)))
        self.exit_widget.set_margin_start(int(round(nx)))
        self.exit_widget.set_margin_top(int(round(ny)))

    def _on_exit_drag_end(self, _gesture, _offset_x, _offset_y):
        self._exit_dragging = False
        if self._exit_dragged:
            GLib.timeout_add(180, self._clear_exit_dragged)
        else:
            self._exit_dragged = False

    def _clear_exit_dragged(self):
        self._exit_dragged = False
        return False

    def _on_exit_save_clicked(self, _button):
        self.exit_popover.popdown()
        self._save_and_exit()

    def _on_exit_discard_clicked(self, _button):
        self.exit_popover.popdown()
        self._discard_and_exit()

    def _has_unsaved_changes(self):
        return self._snapshot() != self._saved_snapshot

    def _touchscreen_mapping_changed(self):
        if not self.in_game:
            return False
        return _touchscreen_mapping(self.layout) != self._initial_touchscreens

    def _save_and_exit(self):
        if not self._save():
            return False
        self._exiting = True
        self.app.quit()
        return True

    def _save(self):
        self._finalize_pending()
        if self._touchscreen_mapping_changed():
            self._show_message(
                tr('物理触摸屏映射已改变，请在独立编辑器中保存后重启会话。'),
                error=True,
                timeout=10000,
            )
            return False
        sync_controllers(self.layout)
        candidate = copy.deepcopy(self.layout)
        reason = os.environ.get("T2K_USBIP_DISABLED", "")
        if reason and any(c.get("backend") == "usbip" for c in candidate["controllers"]):
            self._show_message(trf('{0}。请切换到 Xbox 360 (uinput)，或导出到其他设备。', reason), error=True)
            return False
        ok, message = _write_validated(self.output_path, candidate, self.binary_path)
        if not ok:
            self._show_message(message, error=True, timeout=12000)
            return False
        # A later discard must still notify the session about this checkpoint,
        # especially when the source is a template and output_path is a new file.
        self.exit_code = 0
        self._saved_snapshot = self._snapshot()
        self._show_message(tr('已保存，退出编辑后应用') if self.in_game else tr('已保存'))
        return True

    def _discard_and_exit(self):
        self._finalize_pending()
        self._exiting = True
        self.app.quit()

    def _on_close_request(self, _window):
        self._finalize_pending()
        if self._exiting:
            return False
        self.exit_widget.popup()
        return True

    # --------------------------------------------------------------- import/export
    def _template_menu(self):
        return self._tool_button(
            tr('从内置模板还原'),
            tr('替换当前草稿，可撤销。保存后生效。'),
            self._show_template_picker,
        )

    def _close_template_picker(self):
        overlay = getattr(self, "_template_overlay", None)
        if overlay is not None:
            self._template_overlay = None
            self.root_overlay.remove(overlay)

    def _show_template_picker(self):
        self._close_template_picker()
        overlay = Gtk.Overlay()
        overlay.set_hexpand(True)
        overlay.set_vexpand(True)
        shade = Gtk.Button()
        shade.add_css_class("template-shade")
        shade.set_can_focus(False)
        shade.connect("clicked", lambda _b: self._close_template_picker())
        overlay.set_child(shade)

        panel = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=7)
        panel.add_css_class("panel-card")
        panel.set_halign(Gtk.Align.CENTER)
        panel.set_valign(Gtk.Align.CENTER)
        panel.set_size_request(320, -1)
        panel.set_can_target(True)
        for side in ("top", "bottom", "start", "end"):
            getattr(panel, "set_margin_" + side)(16)
        title = Gtk.Label(label=tr('从内置模板还原'), xalign=0)
        title.add_css_class("section-title")
        title.set_halign(Gtk.Align.START)
        panel.append(title)
        note = Gtk.Label(label=tr('替换当前草稿，可撤销。保存后生效。'), xalign=0, wrap=True)
        note.add_css_class("section-sub")
        note.set_halign(Gtk.Align.START)
        panel.append(note)

        def restore(_button, path):
            self._close_template_picker()
            self._do_import(path, restore=True)

        seen = set()
        for folder in sorted(template_folders()):
            for path in sorted(folder.glob("*.json")):
                if path.name in seen:
                    continue
                try:
                    template, _ = _load_layout_file(path)
                except (OSError, ValueError, KeyError, TypeError):
                    continue
                seen.add(path.name)
                item = Gtk.Button(label=layout_name(template, path))
                reason = os.environ.get("T2K_USBIP_DISABLED")
                if reason and any(c.get("backend") == "usbip" for c in template["controllers"]):
                    item.set_sensitive(False)
                    item.set_tooltip_text(reason)
                item.connect("clicked", restore, path)
                panel.append(item)
        close = Gtk.Button(label=tr('取消'))
        close.connect("clicked", lambda _b: self._close_template_picker())
        panel.append(close)
        overlay.add_overlay(panel)
        self._template_overlay = overlay
        self.root_overlay.add_overlay(overlay)
        self.root_overlay.set_measure_overlay(overlay, False)

    def _import_layout(self):
        self._finalize_pending()

        def chosen(path):
            self._do_import(path)

        _file_dialog_pick(self, tr('导入 Touch2Key 布局'), False, chosen)

    def _do_import(self, path, *, restore=False):
        if not path:
            return
        self._finalize_pending()
        try:
            ok, message = _validate_file(path, _resolve_binary(self.binary_path))
            if not ok:
                self._show_message(message, error=True, timeout=9000)
                return
            new_layout, valid_names = _load_layout_file(path)
        except Exception as exc:
            self._show_message(trf('导入失败：{0}', exc), error=True, timeout=9000)
            return
        if restore and "touchscreens" in self.layout:
            new_layout["touchscreens"] = copy.deepcopy(self.layout["touchscreens"])
        old = self._snapshot()
        self.layout.clear()
        self.layout.update(new_layout)
        self.orientation_name = "landscape" if "landscape" in valid_names else valid_names[0]
        self.layer_index = 0
        self.selected_control = None
        self.canvas.set_selection(None, False)
        self.undo_stack.append(old)
        self.redo_stack.clear()
        self._baseline = self._snapshot()
        self._refresh_all()
        self._build_settings_page()
        self._build_control_inspector()
        reason = os.environ.get("T2K_USBIP_DISABLED")
        if reason and any(c.get("backend") == "usbip" for c in new_layout["controllers"]):
            self._show_message(trf('已导入，但当前设备无法使用 USB/IP。{0}。可切换到 Xbox 360 (uinput) 或导出。', reason),
                               error=True, timeout=10000)
        elif restore:
            self._show_message(trf('已载入 {0}，可撤销。保存后生效。', layout_name(new_layout, path)))
        else:
            self._show_message(trf('已导入 {0}，可按 Ctrl+Z 撤销', layout_name(new_layout, path)))

    def _export_layout(self):
        self._finalize_pending()

        def chosen(folder):
            if folder:
                name = layout_name(self.layout, self.layout_path)
                try:
                    _copy_layout(self.layout, name, self.binary_path, folder)
                    self._show_message(trf('已导出「{0}」到 {1}', name, folder))
                except (ValueError, OSError) as exc:
                    self._show_message(str(exc), error=True, timeout=12000)
        _file_dialog_pick(self, tr('选择布局导出目录'), True, chosen)

    # --------------------------------------------------------------- messages/keys
    def _show_message(self, text, error=False, timeout=None):
        if not hasattr(self, "toast_label"):
            return
        if self._toast_source:
            try:
                GLib.source_remove(self._toast_source)
            except Exception:
                pass
            self._toast_source = 0
        self.toast_label.set_text(str(text))
        if error:
            self.toast_box.add_css_class("error")
        else:
            self.toast_box.remove_css_class("error")
        self.toast_revealer.set_reveal_child(True)
        delay = timeout if timeout is not None else (3200 if not error else 8000)
        self._toast_source = GLib.timeout_add(int(delay), self._hide_toast)

    def _hide_toast(self):
        self._toast_source = 0
        self.toast_revealer.set_reveal_child(False)
        return False

    def _text_focus_active(self):
        focus = self.get_focus()
        if focus is None:
            return False
        interesting = tuple(
            cls for cls in (
                getattr(Gtk, "Text", None),
                getattr(Gtk, "Entry", None),
                getattr(Gtk, "SpinButton", None),
                getattr(Gtk, "TextView", None),
            )
            if isinstance(cls, type)
        )
        widget = focus
        while widget is not None:
            if interesting and isinstance(widget, interesting):
                return True
            widget = widget.get_parent()
        return False

    def _on_key_pressed(self, _controller, keyval, _keycode, state):
        ctrl = bool(state & Gdk.ModifierType.CONTROL_MASK)
        shift = bool(state & Gdk.ModifierType.SHIFT_MASK)
        text_focus = self._text_focus_active()
        if ctrl and keyval in (Gdk.KEY_s, Gdk.KEY_S):
            self._save()
            return True
        if ctrl and not text_focus and keyval in (Gdk.KEY_z, Gdk.KEY_Z):
            if shift:
                self._redo()
            else:
                self._undo()
            return True
        if ctrl and not text_focus and keyval in (Gdk.KEY_y, Gdk.KEY_Y):
            self._redo()
            return True
        if ctrl and not text_focus and keyval in (Gdk.KEY_d, Gdk.KEY_D):
            self._duplicate_selected()
            return True
        if not text_focus and keyval in (Gdk.KEY_Delete, Gdk.KEY_BackSpace):
            self._delete_selected()
            return True
        if not text_focus and keyval == Gdk.KEY_F5:
            self.preview_btn.set_active(not self.preview_btn.get_active())
            return True
        if not text_focus and keyval == Gdk.KEY_Escape:
            if getattr(self, "_template_overlay", None) is not None:
                self._close_template_picker()
            elif self.exit_popover.get_visible():
                self.exit_popover.popdown()
            elif self.selected_control is not None:
                self._select_control(None)
            else:
                self.exit_widget.popup()
            return True
        if not text_focus and not ctrl and keyval in (
            Gdk.KEY_Left, Gdk.KEY_Right, Gdk.KEY_Up, Gdk.KEY_Down
        ):
            step = 0.05 if shift else 0.005
            dx = -step if keyval == Gdk.KEY_Left else (step if keyval == Gdk.KEY_Right else 0.0)
            dy = -step if keyval == Gdk.KEY_Up else (step if keyval == Gdk.KEY_Down else 0.0)
            if self.canvas.nudge_selected(dx, dy):
                return True
        return False


def main(argv=None):
    parser = argparse.ArgumentParser(description=tr('Touch2Key 触屏布局编辑器'))
    parser.add_argument("--layout", required=True, help=tr('要编辑的布局 JSON 路径'))
    parser.add_argument("--touch2key", required=True, help=tr('touch2key 可执行文件路径'))
    parser.add_argument("--in-game", action="store_true", help=tr('游戏内全屏透明覆盖模式'))
    parser.add_argument("--output", help=tr('保存目标路径（缺省写回 --layout）'))
    args = parser.parse_args(argv)

    def checked_layout(path):
        ok, message = _validate_file(path, _resolve_binary(args.touch2key))
        if not ok:
            raise ValueError(message)
        return _load_layout_file(path)[0]

    quick_fd = os.environ.pop("T2K_QUICK_FD", None) if args.in_game else None
    try:
        layout = checked_layout(args.layout)
    except Exception as exc:
        print(trf('touch2key editor: 无法载入布局 {0}: {1}', args.layout, exc), file=sys.stderr)
        if quick_fd is None:
            return 1
        # Keep quick actions usable even if the watched file was deleted.
        layout = {}
        os.environ["T2K_MENU_ERROR"] = tr('无法读取当前文件，请选择其他布局或修复后重载。')

    menu_orientation = None
    if args.in_game:
        menu_orientation = os.environ.get("T2K_LIVE_ORIENTATION")
        live_mode = os.environ.get("T2K_LIVE_MODE")
        if layout and live_mode in dict(MODES):
            layout["touch_mode"] = live_mode
    target_path = args.output or args.layout
    if args.in_game:
        os.environ["T2K_EDITOR_IN_GAME"] = "1"
    start_settings = os.environ.get("T2K_EDITOR_SETTINGS", "").strip().lower() in ("1", "true", "yes", "on")

    holder = {}
    startup_status = {"code": 2}
    app = Gtk.Application(application_id=APP_ID, flags=Gio.ApplicationFlags.NON_UNIQUE)

    def open_editor(settings):
        if quick_fd is not None and os.environ.get("T2K_EDITOR_WRITABLE") == "0":
            holder["window"].message(tr('无法创建用户布局目录，请检查配置路径。'))
            return
        if not layout:
            holder["window"].message(tr('当前布局文件无效，请先切换布局。'))
            return

        def switch_language(old_window, value):
            state = old_window.capture_ui_state()
            set_language()
            notice = trf('界面语言已切换为 {0}',
                         LANGUAGE_NAMES.get(get_language(), get_language()))
            try:
                window = EditorWindow(
                    app,
                    layout,
                    args.layout,
                    target_path,
                    args.touch2key,
                    in_game=args.in_game,
                    initial_orientation=state["orientation"],
                    start_settings=state["tab"] == "settings",
                    on_language_change=switch_language,
                )
                window.restore_ui_state(state)
            except Exception as exc:
                traceback.print_exc()
                old_window._show_message(trf('界面语言切换失败：{0}', exc), error=True)
                return
            holder["window"] = window
            old_window.destroy()
            window._show_message(notice)

        try:
            old = holder.get("window")
            window = EditorWindow(
                app,
                layout,
                args.layout,
                target_path,
                args.touch2key,
                in_game=args.in_game,
                initial_orientation=menu_orientation,
                start_settings=settings,
                on_language_change=switch_language,
            )
            holder["window"] = window
            if old is not None:
                old.destroy()
        except Exception as exc:
            traceback.print_exc()
            print(trf('touch2key editor: 启动失败：{0}', exc), file=sys.stderr)
            startup_status["code"] = 1
            app.quit()

    def on_activate(_app):
        if quick_fd is None:
            open_editor(start_settings)
        else:
            _install_css(Gdk.Display.get_default())
            holder["window"] = QuickMenu(app, int(quick_fd), args.layout, layout,
                                         open_editor, checked_layout, tr('Touch2Key 菜单'),
                                         lambda source, name: _copy_layout(source, name, args.touch2key))

    app.connect("activate", on_activate)
    app.run([sys.argv[0]])
    window = holder.get("window")
    if window is not None:
        return int(getattr(window, "exit_code", 2))
    return int(startup_status["code"])


if __name__ == "__main__":
    sys.exit(main())
