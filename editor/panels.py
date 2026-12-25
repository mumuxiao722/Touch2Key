"""Touch2Key 布局编辑器的属性面板（GTK4 / PyGObject）。

对外接口：

    binding_panel(layout, control, changed) -> Gtk.Widget
    settings_panel(layout, changed) -> Gtk.Widget

两个函数都直接修改传入的 JSON 字典，并在写入后调用无参 changed()。
面板本身不创建滚动容器，由外层编辑器负责滚动与弹出。
"""

from __future__ import annotations

import os
from typing import Any, Callable, Iterable, Optional

import gi

gi.require_version("Gtk", "4.0")
from gi.repository import GObject, Gtk  # noqa: E402

try:
    from .i18n import tr, trf, add_language_listener
except ImportError:
    from i18n import tr, trf, add_language_listener

if __package__:
    from .quick_menu import MODES, exit_title
else:
    from quick_menu import MODES, exit_title


# ---------------------------------------------------------------------------
# 常量与语义表（与 src/semantics.c、src/config.c 对齐）
# ---------------------------------------------------------------------------

SKINS = ("xbox", "ps4", "ps5", "switch")
SKIN_NAMES = {
    "xbox": "Xbox 360",
    "ps4": "DualShock",
    "ps5": "DualSense",
    "switch": "Switch Pro",
}

PAD_TYPES = frozenset(SKINS)
MAX_CONTROLLERS = 8

# 实际手柄类型/后端组合；顺序即界面展示顺序。
PAD_VARIANTS = (
    ("xbox_uinput", "Xbox 360 (uinput)", "xbox", "uinput", False),
    ("xbox_usbip", "Xbox 360 (USB/IP)", "xbox", "usbip", True),
    ("ps4", "DualShock", "ps4", "usbip", True),
    ("ps5", "DualSense", "ps5", "usbip", True),
    ("switch", "Switch Pro", "switch", "usbip", True),
)
PAD_VARIANTS_BY_KEY = {item[0]: item for item in PAD_VARIANTS}

# 直接选择的输入类型；顺序即界面展示顺序。
DEVICE_VARIANTS = (
    ("keyboard", tr('键盘'), "keyboard", "uinput", False),
    ("mouse", tr('鼠标'), "mouse", "touchpad-worker", False),
) + PAD_VARIANTS
DEVICE_VARIANTS_BY_KEY = {item[0]: item for item in DEVICE_VARIANTS}

MODE_DESCRIPTIONS = {
    "touchpad": tr('滑动控制光标'),
    "touchscreen": tr('点击定位光标，相机下滑动转向'),
    "touchscreen_blocked": tr('仅响应屏幕按键，外接鼠标仍可用'),
}

GESTURE_BUTTONS = (
    ("none", tr('无')),
    ("left", tr('左键')),
    ("right", tr('右键')),
)

GESTURE_BUTTON_LABELS = {value: label for value, label in GESTURE_BUTTONS}

DIRECTION_NAMES = (tr('上'), tr('下'), tr('左'), tr('右'))
DEFAULT_DIRECTIONS = ["w", "s", "a", "d"]

KEY_ROWS: tuple[tuple[tuple[str, str], ...], ...] = (
    tuple((f"f{i}", f"F{i}") for i in range(1, 7)),
    tuple((f"f{i}", f"F{i}") for i in range(7, 13)),
    tuple((str(i), str(i)) for i in range(1, 10))
    + (("0", "0"), ("backspace", "⌫")),
    (("tab", "Tab"),)
    + tuple((c, c.upper()) for c in "qwertyuiop"),
    (("left_ctrl", "LCtrl"),)
    + tuple((c, c.upper()) for c in "asdfghjkl")
    + (("enter", "Enter"),),
    (("left_shift", "LShift"),)
    + tuple((c, c.upper()) for c in "zxcvbnm")
    + (("right_shift", "RShift"),),
    (
        ("left_meta", "LMeta"),
        ("left_alt", "LAlt"),
        ("space", "Space"),
        ("right_alt", "RAlt"),
        ("right_meta", "RMeta"),
        ("right_ctrl", "RCtrl"),
    ),
    (
        ("grave", "\u0060"),
        ("minus", "-"),
        ("equal", "="),
        ("leftbrace", "["),
        ("rightbrace", "]"),
        ("backslash", "\\"),
        ("semicolon", ";"),
        ("apostrophe", "'"),
        ("comma", ","),
        ("period", "."),
        ("slash", "/"),
    ),
    (
        ("escape", "Esc"),
        ("insert", "Ins"),
        ("home", "Home"),
        ("pageup", "PgUp"),
        ("end", "End"),
        ("pagedown", "PgDn"),
        ("delete", "Del"),
    ),
    (("up", "↑"), ("left", "←"), ("down", "↓"), ("right", "→")),
)

KEY_LABELS = {token: label for row in KEY_ROWS for token, label in row}
KEY_LABELS.update({c: c.upper() for c in "abcdefghijklmnopqrstuvwxyz"})
KEY_LABELS.update({str(i): str(i) for i in range(10)})

KEY_ALIASES = {
    "esc": "escape",
    "return": "enter",
    "dot": "period",
    "left_control": "left_ctrl",
    "right_control": "right_ctrl",
}

ALL_KEY_TOKENS = frozenset(KEY_LABELS) | frozenset("abcdefghijklmnopqrstuvwxyz0123456789")

PAD_BUTTON_SEMANTICS = frozenset(
    (
        "south",
        "east",
        "west",
        "north",
        "left_bumper",
        "right_bumper",
        "back",
        "start",
        "guide",
        "left_stick_click",
        "right_stick_click",
        "touchpad_click",
        "mic_mute",
        "capture",
        "left_trigger",
        "right_trigger",
        "dpad_up",
        "dpad_down",
        "dpad_left",
        "dpad_right",
    )
)

PAD_ANALOG_SEMANTICS = frozenset(("left_stick", "right_stick", "dpad"))

MOUSE_BUTTON_SEMANTICS = frozenset(
    ("left_button", "right_button", "middle_button", "wheel_up", "wheel_down")
)

SEMANTIC_LABELS = {
    "exit_session": exit_title(),
    "exit": exit_title(),
    "wasd": tr('WASD 方向组'),
    "south": tr('南键 / 下'),
    "east": tr('东键 / 右'),
    "west": tr('西键 / 左'),
    "north": tr('北键 / 上'),
    "left_bumper": tr('左肩键'),
    "right_bumper": tr('右肩键'),
    "back": tr('返回'),
    "start": tr('开始'),
    "guide": tr('主页键'),
    "left_stick_click": tr('L3 左摇杆按下'),
    "right_stick_click": tr('R3 右摇杆按下'),
    "touchpad_click": tr('触控板按下'),
    "mic_mute": tr('麦克风静音'),
    "capture": "Capture",
    "left_trigger": tr('左扳机'),
    "right_trigger": tr('右扳机'),
    "left_stick": tr('左摇杆'),
    "right_stick": tr('右摇杆'),
    "dpad": tr('方向键（八向）'),
    "dpad_up": tr('方向键上'),
    "dpad_down": tr('方向键下'),
    "dpad_left": tr('方向键左'),
    "dpad_right": tr('方向键右'),
    "left_button": tr('鼠标左键'),
    "right_button": tr('鼠标右键'),
    "middle_button": tr('鼠标中键'),
    "wheel_up": tr('滚轮向上'),
    "wheel_down": tr('滚轮向下'),
    "touchpad": tr('触控板'),
}

SKIN_LAYOUT = {
    "xbox": {
        "face": {"south": "A", "east": "B", "west": "X", "north": "Y"},
        "lt": "LT",
        "lb": "LB",
        "rb": "RB",
        "rt": "RT",
        "back": "View",
        "guide": "XBOX",
        "start": "Menu",
        "touchpad": False,
        "mic": False,
        "ps_layout": False,
    },
    "ps4": {
        "face": {"south": "×", "east": "○", "west": "□", "north": "△"},
        "lt": "L2",
        "lb": "L1",
        "rb": "R1",
        "rt": "R2",
        "back": "Share",
        "guide": "PS",
        "start": "Options",
        "touchpad": True,
        "mic": False,
        "ps_layout": True,
    },
    "ps5": {
        "face": {"south": "×", "east": "○", "west": "□", "north": "△"},
        "lt": "L2",
        "lb": "L1",
        "rb": "R1",
        "rt": "R2",
        "back": "Create",
        "guide": "PS",
        "start": "Options",
        "touchpad": True,
        "mic": True,
        "ps_layout": True,
    },
    "switch": {
        "face": {"south": "B", "east": "A", "west": "Y", "north": "X"},
        "lt": "ZL",
        "lb": "L",
        "rb": "R",
        "rt": "ZR",
        "back": "−",
        "guide": "Home",
        "start": "+",
        "capture": "Capture",
        "touchpad": False,
        "mic": False,
        "ps_layout": False,
    },
}

CONTROL_TYPE_LABELS = {
    "button": tr('按键'),
    "joystick": tr('摇杆'),
    "dpad": tr('方向键'),
    "touchpad": tr('触控板'),
    "layer_switch_button": tr('图层切换'),
    "layer_switch": tr('图层切换'),
}

DEVICE_KIND_LABELS = {
    "pad": tr('手柄'),
    "keyboard": tr('键盘'),
    "mouse": tr('鼠标'),
    "unknown": tr('未知'),
}


# ---------------------------------------------------------------------------
# 通用辅助
# ---------------------------------------------------------------------------

_CSS_INSTALLED = False

_PANEL_CSS = b"""
.t2k-panels-root {
  background-color: #0f141c;
  color: #e8eef7;
  padding: 14px;
  border-radius: 18px;
}
.layout-settings {
  padding: 0;
  background-color: transparent;
}
.layout-settings .t2k-panels-section {
  padding: 10px;
}
.layout-settings .t2k-panels-section .t2k-panels-section {
  padding: 7px;
}
.layout-settings .t2k-panels-chip {
  padding: 4px;
}
.layout-settings spinbutton.t2k-panels-entry {
  padding: 2px 3px;
}
.layout-settings spinbutton button {
  min-width: 26px;
  min-height: 28px;
  padding: 2px;
  border-radius: 6px;
}
.t2k-panels-title {
  font-size: 19px;
  font-weight: 700;
  color: #f7faff;
}
.t2k-panels-subtitle {
  font-size: 12px;
  color: #91a0b5;
}
.t2k-panels-section {
  background-color: #161d28;
  border: 1px solid #263244;
  border-radius: 14px;
  padding: 12px;
}
.t2k-panels-section-title {
  font-size: 14px;
  font-weight: 700;
  color: #eef4fc;
}
.t2k-panels-muted {
  font-size: 12px;
  color: #91a0b5;
}
.t2k-panels-note {
  font-size: 12px;
  color: #f2cc7a;
  background-color: #2a2417;
  border: 1px solid #4a3b1e;
  border-radius: 9px;
  padding: 7px 9px;
}
.t2k-panels-error {
  font-size: 12px;
  color: #ffaaaa;
}
.t2k-panels-chip,
.t2k-panels-key,
.t2k-panels-zone {
  background-image: none;
  background-color: #1d2735;
  color: #dce7f5;
  border: 1px solid #33435a;
  border-radius: 10px;
  padding: 5px 8px;
  min-height: 34px;
  font-size: 12px;
  font-weight: 600;
  box-shadow: none;
  text-shadow: none;
}
.t2k-panels-chip:hover,
.t2k-panels-key:hover,
.t2k-panels-zone:hover {
  background-color: #27364c;
  border-color: #536c8d;
}
.t2k-panels-chip-active,
.t2k-panels-key-active,
.t2k-panels-zone-active {
  background-color: #2b67d6;
  color: #ffffff;
  border-color: #79adff;
}
.t2k-panels-chip:disabled,
.t2k-panels-key:disabled,
.t2k-panels-zone:disabled {
  background-color: #131922;
  color: #566276;
  border-color: #1f2937;
}
.t2k-panels-key {
  border-radius: 7px;
  padding: 2px 2px;
  min-width: 0px;
  min-height: 36px;
  font-size: 11px;
}
.t2k-panels-slot {
  background-image: none;
  background-color: #18212e;
  color: #dce7f5;
  border: 1px solid #2c3a4f;
  border-radius: 11px;
  padding: 8px 10px;
  box-shadow: none;
}
.t2k-panels-slot:hover {
  background-color: #223047;
  border-color: #536c8d;
}
.t2k-panels-slot-active,
.layout-settings .t2k-panels-slot:checked {
  background-color: #203a69;
  border-color: #79adff;
}
.t2k-panels-slot:disabled {
  background-color: #131922;
  color: #566276;
  border-color: #1f2937;
}
.t2k-panels-device-card {
  background-color: #111923;
  border: 1px solid #2b3b50;
  border-radius: 11px;
  padding: 8px;
}
.t2k-panels-badge {
  font-size: 10px;
  color: #9fd0ff;
  background-color: #1c2c46;
  border-radius: 7px;
  padding: 1px 6px;
}
.t2k-panels-badge-warn {
  color: #f2cc7a;
  background-color: #332b1a;
}
.t2k-panels-entry {
  background-image: none;
  background-color: #111821;
  color: #edf4ff;
  border: 1px solid #33435a;
  border-radius: 9px;
  padding: 7px 9px;
  min-height: 30px;
}
.t2k-panels-entry:focus {
  border-color: #6ea4ff;
}
.t2k-panels-invalid {
  border-color: #e06767;
  background-color: #2a1719;
}
.t2k-panels-switch {
  background-image: none;
  background-color: #1d2735;
  border: 1px solid #33435a;
}
.t2k-panels-pad-frame {
  background-color: #131b26;
  border: 1px solid #2a384d;
  border-radius: 16px;
  padding: 10px;
}
.t2k-panels-mouse-frame {
  background-color: #131b26;
  border: 1px solid #2a384d;
  border-radius: 18px;
  padding: 12px;
}
.t2k-panels-keyboard-frame {
  background-color: #131b26;
  border: 1px solid #2a384d;
  border-radius: 14px;
  padding: 8px;
}
.t2k-panels-stick-module,
.t2k-panels-face-module,
.t2k-panels-dpad-module {
  background-color: #182231;
  border: 1px solid #2d3c52;
  border-radius: 12px;
  padding: 6px;
}
.t2k-panels-danger {
  color: #ffb1b1;
  border-color: #5d3035;
  background-color: #2b191c;
}
.t2k-panels-danger:hover {
  background-color: #402126;
  border-color: #9a4d58;
}
"""


def _install_css(widget: Gtk.Widget) -> None:
    global _CSS_INSTALLED
    if _CSS_INSTALLED:
        return
    try:
        display = widget.get_display()
        if display is None:
            return
        provider = Gtk.CssProvider()
        provider.load_from_data(_PANEL_CSS)
        Gtk.StyleContext.add_provider_for_display(
            display, provider, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION
        )
        _CSS_INSTALLED = True
    except Exception:
        # 样式由编辑器外层统一提供时仍可正常构建控件。
        return


def _notify(changed: Optional[Callable[[], None]]) -> None:
    if callable(changed):
        changed()


def _is_dict(value: Any) -> bool:
    return isinstance(value, dict)


def _dict_at(parent: dict, key: str) -> dict:
    value = parent.get(key)
    return value if isinstance(value, dict) else {}


def _ensure_dict(parent: dict, key: str) -> dict:
    value = parent.get(key)
    if not isinstance(value, dict):
        value = {}
        parent[key] = value
    return value


def _as_bool(value: Any, default: bool = False) -> bool:
    return value if isinstance(value, bool) else default


def _as_int(value: Any, default: int, lo: int, hi: int) -> int:
    if isinstance(value, bool):
        return default
    if isinstance(value, int):
        out = value
    elif isinstance(value, float) and value.is_integer():
        out = int(value)
    else:
        return default
    return max(lo, min(hi, out))


def _as_float(value: Any, default: float, lo: float, hi: float) -> float:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return default
    out = float(value)
    if out != out:  # NaN
        return default
    return max(lo, min(hi, out))


def _utf8_len(text: str) -> int:
    return len(text.encode("utf-8"))


def _set_class(widget: Gtk.Widget, css_class: str, enabled: bool) -> None:
    if enabled:
        widget.add_css_class(css_class)
    else:
        widget.remove_css_class(css_class)


def _clear_box(box: Gtk.Box) -> None:
    child = box.get_first_child()
    while child is not None:
        nxt = child.get_next_sibling()
        box.remove(child)
        child = nxt


def _connect_map_refresh(widget: Gtk.Widget, callback: Callable[[], None]) -> None:
    """切回面板可见时刷新，用于同步另一面板对设备列表的修改。"""
    def on_map(*_args) -> None:
        callback()

    try:
        widget.connect("map", on_map)
        return
    except Exception:
        pass
    try:
        def on_mapped(w: Gtk.Widget, _pspec: Any) -> None:
            if w.get_mapped():
                callback()

        widget.connect("notify::mapped", on_mapped)
    except Exception:
        pass


def _label(
    text: str,
    *,
    css_class: Optional[str] = None,
    wrap: bool = True,
    xalign: float = 0.0,
    hexpand: bool = False,
) -> Gtk.Label:
    widget = Gtk.Label()
    widget.set_text(text)
    widget.set_wrap(wrap)
    widget.set_xalign(xalign)
    if css_class:
        widget.add_css_class(css_class)
    if hexpand:
        widget.set_hexpand(True)
    return widget


def _separator() -> Gtk.Separator:
    sep = Gtk.Separator(orientation=Gtk.Orientation.HORIZONTAL)
    sep.set_margin_top(4)
    sep.set_margin_bottom(4)
    return sep


def _root_box(*, min_width: int = -1) -> Gtk.Box:
    root = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=10)
    root.add_css_class("t2k-panels-root")
    root.set_size_request(min_width, -1)
    root.set_hexpand(True)
    _install_css(root)
    return root


def _section(title: str, subtitle: Optional[str] = None) -> tuple[Gtk.Box, Gtk.Box]:
    card = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
    card.add_css_class("t2k-panels-section")
    card.append(_label(title, css_class="t2k-panels-section-title"))
    if subtitle:
        card.append(_label(subtitle, css_class="t2k-panels-muted"))
    body = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=7)
    card.append(body)
    return card, body


def _chip(
    text: str,
    *,
    active: bool = False,
    sensitive: bool = True,
    on_click: Optional[Callable[[], None]] = None,
    tooltip: Optional[str] = None,
) -> Gtk.Button:
    button = Gtk.Button()
    button.set_label(text)
    button.add_css_class("t2k-panels-chip")
    button.set_hexpand(True)
    button.set_size_request(-1, 36)
    _set_class(button, "t2k-panels-chip-active", active)
    button.set_sensitive(sensitive)
    if tooltip:
        button.set_tooltip_text(tooltip)
    if on_click is not None:
        button.connect("clicked", lambda _b: on_click())
    return button


def _segmented(
    options: Iterable[tuple[str, str]],
    current: str,
    on_select: Callable[[str], Optional[bool]],
    *,
    tooltips: Optional[dict[str, str]] = None,
    homogeneous: bool = True,
) -> Gtk.Box:
    box = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=5)
    box.set_homogeneous(homogeneous)
    buttons: dict[str, Gtk.Button] = {}

    def select(value: str) -> None:
        if on_select(value) is False:
            return
        for key, button in buttons.items():
            _set_class(button, "t2k-panels-chip-active", key == value)

    for value, label in options:
        button = _chip(
            label,
            active=(value == current),
            on_click=lambda v=value: select(v),
            tooltip=(tooltips or {}).get(value),
        )
        buttons[value] = button
        box.append(button)
    return box


def _switch_row(
    title: str,
    subtitle: str,
    active: bool,
    on_change: Callable[[bool], None],
    *,
    sensitive: bool = True,
    tooltip: Optional[str] = None,
) -> Gtk.Box:
    row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=10)
    text = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=2)
    text.set_hexpand(True)
    text.append(_label(title))
    if subtitle:
        text.append(_label(subtitle, css_class="t2k-panels-muted"))
    switch = Gtk.Switch()
    switch.set_active(bool(active))
    switch.set_halign(Gtk.Align.END)
    switch.set_valign(Gtk.Align.CENTER)
    switch.add_css_class("t2k-panels-switch")
    switch.set_sensitive(bool(sensitive))
    if tooltip:
        switch.set_tooltip_text(tooltip)
        text.set_tooltip_text(tooltip)
    switch.connect("notify::active", lambda sw, _p: on_change(bool(sw.get_active())))
    row.append(text)
    row.append(switch)
    return row


def _entry_row(
    title: str,
    value: str,
    placeholder: str,
    on_change: Callable[[str, Gtk.Entry], None],
    *,
    subtitle: Optional[str] = None,
) -> tuple[Gtk.Box, Gtk.Entry]:
    box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=4)
    box.append(_label(title))
    if subtitle:
        box.append(_label(subtitle, css_class="t2k-panels-muted"))
    entry = Gtk.Entry()
    entry.set_text(value if isinstance(value, str) else "")
    entry.set_placeholder_text(placeholder)
    entry.add_css_class("t2k-panels-entry")
    entry.connect("changed", lambda e: on_change(e.get_text(), e))
    box.append(entry)
    return box, entry


def _number_row(
    title: str,
    value: float,
    lo: float,
    hi: float,
    step: float,
    digits: int,
    on_change: Callable[[float | int], None],
    *,
    subtitle: Optional[str] = None,
    scale: bool = True,
) -> Gtk.Box:
    box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=4)
    box.append(_label(title))
    if subtitle:
        box.append(_label(subtitle, css_class="t2k-panels-muted"))
    controls = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
    controls.set_hexpand(True)

    spin = Gtk.SpinButton.new_with_range(lo, hi, step)
    spin.set_digits(digits)
    spin.set_numeric(True)
    spin.set_size_request(88, -1)
    spin.set_value(value)
    spin.add_css_class("t2k-panels-entry")

    scale_widget: Optional[Gtk.Scale] = None
    if scale:
        scale_widget = Gtk.Scale.new_with_range(Gtk.Orientation.HORIZONTAL, lo, hi, step)
        scale_widget.set_digits(digits)
        scale_widget.set_draw_value(False)
        scale_widget.set_hexpand(True)
        scale_widget.set_value(value)

    syncing = {"on": False}

    def commit(raw: float) -> None:
        clamped = max(lo, min(hi, float(raw)))
        if digits == 0:
            out: float | int = int(round(clamped))
        else:
            out = round(clamped, digits)
        on_change(out)

    def from_scale(sw: Gtk.Scale) -> None:
        if syncing["on"]:
            return
        val = float(sw.get_value())
        syncing["on"] = True
        spin.set_value(val)
        syncing["on"] = False
        commit(val)

    def from_spin(sw: Gtk.SpinButton) -> None:
        if syncing["on"]:
            return
        val = float(sw.get_value())
        syncing["on"] = True
        if scale_widget is not None:
            scale_widget.set_value(val)
        syncing["on"] = False
        commit(val)

    if scale_widget is not None:
        scale_widget.connect("value-changed", from_scale)
        controls.append(scale_widget)
    spin.connect("value-changed", from_spin)
    controls.append(spin)
    box.append(controls)
    return box


def _key_display(token: str) -> str:
    return KEY_LABELS.get(token, token)


def _canonical_key_token(token: str) -> str:
    if not isinstance(token, str):
        return ""
    lowered = token.strip().lower()
    return KEY_ALIASES.get(lowered, lowered)


def _valid_key_token(token: str) -> bool:
    return isinstance(token, str) and _canonical_key_token(token) in ALL_KEY_TOKENS


def _parse_combo(semantic: Any) -> list[str]:
    if not isinstance(semantic, str) or not semantic.startswith("combo:"):
        return []
    parts = [_canonical_key_token(p) for p in semantic[6:].split("+")]
    if 2 <= len(parts) <= 4 and all(p in ALL_KEY_TOKENS for p in parts):
        return parts
    return []


def _combo_semantic(keys: Iterable[str]) -> str:
    return "combo:" + "+".join(keys)


def _controllers(layout: dict) -> list[dict]:
    arr = layout.get("controllers")
    if not isinstance(arr, list):
        return []
    out: list[dict] = []
    for item in arr:
        if isinstance(item, dict) and isinstance(item.get("id"), str) and item.get("id"):
            out.append(item)
    return out


def _controller_kind(ctrl: dict) -> str:
    ctype = ctrl.get("type")
    if ctype in PAD_TYPES:
        return "pad"
    if ctype == "keyboard":
        return "keyboard"
    if ctype == "mouse":
        return "mouse"
    return "unknown"


def _find_controller(layout: dict, controller_id: Optional[str]) -> Optional[dict]:
    if not isinstance(controller_id, str) or not controller_id:
        return None
    for ctrl in _controllers(layout):
        if ctrl.get("id") == controller_id:
            return ctrl
    return None


def _usbip_disabled_reason() -> str:
    """非空时表示环境禁止 USB/IP；内容本身是展示给用户的原因。"""
    return os.environ.get("T2K_USBIP_DISABLED", "").strip()


def _pad_option_requires_usbip(ctype: Any, backend: Any) -> bool:
    return backend == "usbip" or ctype in ("ps4", "ps5", "switch")


def _pad_variant_key(ctype: Any, backend: Any) -> str:
    for key, _label, vtype, vbackend, _requires in PAD_VARIANTS:
        if ctype == vtype and backend == vbackend:
            return key
    return ""


def _pad_variant_label(ctype: Any, backend: Any) -> str:
    key = _pad_variant_key(ctype, backend)
    if key:
        return PAD_VARIANTS_BY_KEY[key][1]
    if ctype in ("ps4", "ps5", "switch") and backend == "uinput":
        return trf('{0} / uinput（无效）', SKIN_NAMES.get(ctype, str(ctype)))
    if isinstance(ctype, str) and isinstance(backend, str):
        return f"{ctype} / {backend}"
    return str(ctype or tr('未知'))


def _controller_variant_label(ctrl: dict) -> str:
    variant_key = _variant_for_controller(ctrl)
    if variant_key:
        return DEVICE_VARIANTS_BY_KEY[variant_key][1]
    return _controller_detail_label(ctrl)


def _controller_detail_label(ctrl: dict) -> str:
    kind = _controller_kind(ctrl)
    ctype = ctrl.get("type", "unknown")
    backend = ctrl.get("backend", "unknown")
    return trf('{0} · 类型={1} · 后端={2}', DEVICE_KIND_LABELS.get(kind, kind), ctype, backend)


def _pad_caption(skin, semantic):
    info = SKIN_LAYOUT.get(skin, SKIN_LAYOUT["xbox"])
    key = {"left_bumper": "lb", "right_bumper": "rb", "left_trigger": "lt",
           "right_trigger": "rt", "back": "back", "start": "start", "guide": "guide"}.get(semantic)
    if key:
        return info[key]
    return info["face"].get(semantic) or {
        "left_stick_click": "L3", "right_stick_click": "R3",
        "dpad_up": "↑", "dpad_down": "↓", "dpad_left": "←", "dpad_right": "→",
        "mic_mute": tr("静音"), "capture": "Capture", "touchpad_click": tr("触控板"),
    }.get(semantic, SEMANTIC_LABELS.get(semantic, semantic))


def sync_button_label(layout, control):
    """Custom captions always take precedence over device defaults."""
    if control.get("auto_label") is not True or control.get("type") != "button":
        return
    action = control.get("action")
    if action:
        control["label"] = {"edit_layout": tr('控件编辑'), "edit_settings": tr('布局编辑'),
                            "toggle_gui": "GUI",
                            "exit_session": exit_title(),
                            "exit": exit_title()}.get(action, action)
        return
    bind = _dict_at(control, "bind")
    device = _find_controller(layout, bind.get("device"))
    semantic = bind.get("semantic")
    if not device or not isinstance(semantic, str):
        return
    if _controller_kind(device) == "pad":
        control["label"] = _pad_caption(device.get("type"), semantic)
    elif _controller_kind(device) == "keyboard":
        control["label"] = semantic.removeprefix("combo:").upper()
    else:
        control["label"] = SEMANTIC_LABELS.get(semantic, semantic)


def _bound_device_ids(layout: dict) -> set[str]:
    used: set[str] = set()
    orientations = layout.get("orientations")
    if isinstance(orientations, dict):
        orient_values = orientations.values()
    elif isinstance(orientations, list):
        orient_values = orientations
    else:
        orient_values = ()
    for orient in orient_values:
        if not isinstance(orient, dict):
            continue
        layers = orient.get("layers")
        if not isinstance(layers, list):
            continue
        for layer in layers:
            if not isinstance(layer, dict):
                continue
            controls = layer.get("controls")
            if not isinstance(controls, list):
                continue
            for item in controls:
                if not isinstance(item, dict):
                    continue
                bind = item.get("bind")
                if not isinstance(bind, dict):
                    continue
                device = bind.get("device")
                if isinstance(device, str) and device:
                    used.add(device)
    return used


def _normalize_pad_slots(layout: dict) -> None:
    """让 primary / experimental 始终满足 config.c 的多手柄规则。"""
    controllers = layout.get("controllers")
    if not isinstance(controllers, list):
        return
    pads = [c for c in controllers if isinstance(c, dict) and _controller_kind(c) == "pad"]
    if not pads:
        return
    if len(pads) == 1:
        pad = pads[0]
        pad["primary"] = True
        pad.pop("experimental", None)
        return
    primary_idx = 0
    for idx, pad in enumerate(pads):
        if pad.get("primary") is True:
            primary_idx = idx
            break
    for idx, pad in enumerate(pads):
        if idx == primary_idx:
            pad["primary"] = True
            pad.pop("experimental", None)
        else:
            pad.pop("primary", None)
            pad["experimental"] = True


def _find_unique_device_id(layout: dict, prefix: str) -> str:
    used = {
        ctrl.get("id")
        for ctrl in _controllers(layout)
        if isinstance(ctrl.get("id"), str) and ctrl.get("id")
    }
    index = 0
    while f"{prefix}{index}" in used:
        index += 1
    return f"{prefix}{index}"


_CONTROLLER_BACKENDS = {
    "xbox": frozenset(("uinput", "usbip")),
    "ps4": frozenset(("usbip",)),
    "ps5": frozenset(("usbip",)),
    "switch": frozenset(("usbip",)),
    "keyboard": frozenset(("uinput",)),
    "mouse": frozenset(("touchpad-worker", "uinput")),
}


def ensure_controller(layout: dict, kind: str, backend: str, *, extra_pad=False) -> Optional[dict]:
    """Return an existing or newly appended controller dict for kind/backend.

    ``kind`` is the controller type (xbox, ps4, ps5, switch, keyboard, mouse).
    Existing controllers with the same type/backend are reused.  Returns None
    for an unsupported combination, a new USB/IP controller while USB/IP is
    disabled, or when the 8-controller limit is reached.
    """
    if not isinstance(layout, dict) or not isinstance(kind, str) or not isinstance(backend, str):
        return None
    allowed = _CONTROLLER_BACKENDS.get(kind)
    if not allowed or backend not in allowed:
        return None
    controllers = layout.get("controllers")
    if not isinstance(controllers, list):
        controllers = []
        layout["controllers"] = controllers

    if extra_pad and kind not in PAD_TYPES:
        return None
    exact = None
    same_kind = None
    for ctrl in controllers:
        if not isinstance(ctrl, dict):
            continue
        cid = ctrl.get("id")
        if not isinstance(cid, str) or not cid:
            continue
        ctype = ctrl.get("type")
        if not extra_pad and ctype == kind and ctrl.get("backend") == backend:
            if kind in PAD_TYPES:
                if ctrl.get("primary") is True:
                    return ctrl
            if exact is None:
                exact = ctrl
        elif kind in ("keyboard", "mouse") and ctype == kind and same_kind is None:
            same_kind = ctrl
    if exact is not None:
        return exact
    # config.c accepts at most one keyboard and one mouse controller.
    if same_kind is not None:
        return same_kind
    if backend == "usbip" and _usbip_disabled_reason():
        return None
    if len(controllers) >= MAX_CONTROLLERS:
        return None
    prefix = {"keyboard": "kbd", "mouse": "mouse"}.get(kind, "pad")
    new_id = _find_unique_device_id(layout, prefix)
    ctrl = {"id": new_id, "type": kind, "backend": backend}
    controllers.append(ctrl)
    if kind in PAD_TYPES:
        _normalize_pad_slots(layout)
    return ctrl


def sync_controllers(layout: dict) -> None:
    """Keep devices referenced in any orientation and select one primary pad."""
    if not isinstance(layout, dict):
        return
    controllers = layout.get("controllers")
    if not isinstance(controllers, list):
        controllers = []
        layout["controllers"] = controllers
    used = _bound_device_ids(layout)
    kept = []
    seen = set()
    for ctrl in controllers:
        if not isinstance(ctrl, dict):
            continue
        cid = ctrl.get("id")
        if not isinstance(cid, str) or not cid or cid in seen:
            continue
        if cid not in used:
            continue
        seen.add(cid)
        kept.append(ctrl)
    controllers[:] = kept
    _normalize_pad_slots(layout)


def _variant_entry(variant_key: Optional[str]) -> Optional[tuple]:
    if not isinstance(variant_key, str):
        return None
    return DEVICE_VARIANTS_BY_KEY.get(variant_key)


def _variant_for_controller(ctrl: Optional[dict]) -> str:
    if not isinstance(ctrl, dict):
        return ""
    kind = _controller_kind(ctrl)
    if kind == "keyboard":
        return "keyboard"
    if kind == "mouse":
        return "mouse"
    if kind == "pad":
        ctype = ctrl.get("type")
        backend = ctrl.get("backend")
        for key, _label, vtype, vbackend, _requires in PAD_VARIANTS:
            if ctype == vtype and backend == vbackend:
                return key
    return ""


def _controller_matches_variant(ctrl: Optional[dict], variant_key: str) -> bool:
    entry = _variant_entry(variant_key)
    if not isinstance(ctrl, dict) or entry is None:
        return False
    _key, _label, kind, backend, _requires = entry
    if kind == "keyboard":
        return _controller_kind(ctrl) == "keyboard"
    if kind == "mouse":
        return _controller_kind(ctrl) == "mouse"
    return ctrl.get("type") == kind and ctrl.get("backend") == backend


def _find_controller_for_variant(
    layout: dict, variant_key: str, preferred_id: Optional[str] = None
) -> Optional[dict]:
    preferred = _find_controller(layout, preferred_id)
    if preferred is not None and _controller_matches_variant(preferred, variant_key):
        return preferred
    entry = _variant_entry(variant_key)
    if entry is None:
        return None
    matches = [c for c in _controllers(layout) if _controller_matches_variant(c, variant_key)]
    for ctrl in matches:
        if entry[2] in PAD_TYPES and ctrl.get("primary") is True:
            return ctrl
    return matches[0] if matches else None


def _select_initial_variant(
    layout: dict, control_type: str, bound_ctrl: Optional[dict], usbip_reason: str
) -> str:
    bound_variant = _variant_for_controller(bound_ctrl)
    if bound_variant and bound_ctrl is not None and _device_compatible(
        _controller_kind(bound_ctrl), control_type
    ):
        return bound_variant
    for ctrl in _controllers(layout):
        if not _device_compatible(_controller_kind(ctrl), control_type):
            continue
        key = _variant_for_controller(ctrl)
        entry = _variant_entry(key)
        if entry is None:
            continue
        if entry[4] and usbip_reason:
            continue
        return key
    if control_type == "touchpad":
        return "mouse"
    return "xbox_uinput"


def _control_type(control: dict) -> str:
    ctype = control.get("type", "button")
    if ctype == "layer_switch":
        return "layer_switch_button"
    return ctype if isinstance(ctype, str) else "button"


def _device_compatible(kind: str, control_type: str) -> bool:
    if control_type in ("layer_switch_button", "layer_switch"):
        return False
    if control_type in ("joystick", "dpad"):
        return kind in ("pad", "keyboard")
    if control_type == "touchpad":
        return kind == "mouse"
    if control_type == "button":
        return kind in ("pad", "keyboard", "mouse")
    return False


def _default_semantic(kind: str, control_type: str) -> str:
    if kind == "pad":
        if control_type == "joystick":
            return "left_stick"
        if control_type == "dpad":
            return "dpad"
        return "south"
    if kind == "keyboard":
        if control_type in ("joystick", "dpad"):
            return "wasd"
        return "space"
    if kind == "mouse":
        if control_type == "touchpad":
            return "touchpad"
        return "left_button"
    return ""


def _semantic_valid_for(kind: str, control_type: str, semantic: Any) -> bool:
    if not isinstance(semantic, str) or not semantic:
        return False
    if kind == "keyboard":
        if control_type == "button":
            if semantic.startswith("combo:"):
                return bool(_parse_combo(semantic))
            return _valid_key_token(semantic)
        if control_type in ("joystick", "dpad"):
            return semantic == "wasd"
        return False
    if kind == "pad":
        if control_type == "button":
            return semantic in PAD_BUTTON_SEMANTICS
        if control_type == "joystick":
            return semantic in ("left_stick", "right_stick")
        if control_type == "dpad":
            return semantic in ("dpad", "dpad_up", "dpad_down", "dpad_left", "dpad_right")
        return False
    if kind == "mouse":
        if control_type == "button":
            return semantic in MOUSE_BUTTON_SEMANTICS
        if control_type == "touchpad":
            return semantic == "touchpad"
        return False
    return False


def _semantic_label(kind: str, semantic: Any) -> str:
    if not isinstance(semantic, str) or not semantic:
        return tr('未绑定')
    if semantic.startswith("combo:"):
        keys = _parse_combo(semantic)
        if keys:
            return tr('组合键 ') + " + ".join(_key_display(k) for k in keys)
        return semantic
    if kind == "keyboard" and _valid_key_token(semantic):
        token = _canonical_key_token(semantic)
        label = _key_display(token)
        return trf('键盘 {0}', label) if label.lower() == token else trf('键盘 {0}（{1}）', label, token)
    if semantic in SEMANTIC_LABELS:
        return SEMANTIC_LABELS[semantic]
    return semantic


def _ensure_bind(control: dict) -> dict:
    bind = _ensure_dict(control, "bind")
    control.pop("action", None)
    control.pop("draggable", None)
    return bind


def _read_directions(control: dict) -> Optional[list[str]]:
    for container in (control, _dict_at(control, "bind")):
        value = container.get("directions")
        if isinstance(value, list):
            return [v if isinstance(v, str) else "" for v in value[:4]]
    return None


def _effective_directions(control: dict, semantic: Any = None) -> list[str]:
    stored = _read_directions(control)
    if stored is None:
        if semantic == "wasd":
            return list(DEFAULT_DIRECTIONS)
        return ["", "", "", ""]
    out = list(stored)
    while len(out) < 4:
        out.append("")
    return out


def _clear_directions(control: dict) -> None:
    control.pop("directions", None)
    bind = control.get("bind")
    if isinstance(bind, dict):
        bind.pop("directions", None)


def _write_directions(control: dict, bind: dict, values: list[str]) -> None:
    clean = [v if _valid_key_token(v) else "" for v in values[:4]]
    while len(clean) < 4:
        clean.append("")
    # config.c 禁止同时在 control 和 bind 上写 directions；保持已有位置，默认写入 bind。
    if isinstance(control.get("directions"), list):
        control["directions"] = clean
        bind.pop("directions", None)
    else:
        control.pop("directions", None)
        bind["directions"] = clean


def _normalize_control_for_binding(
    control: dict,
    control_type: str,
    kind: str,
    semantic: Any,
) -> None:
    """在改变绑定后清掉不再合法的附属选项，避免生成无法通过 config.c 的配置。"""
    if not (
        kind == "keyboard"
        and control_type in ("joystick", "dpad")
        and semantic == "wasd"
    ):
        _clear_directions(control)

    sem = semantic if isinstance(semantic, str) else ""
    if control.get("follow_mouse") is True:
        if not (
            control_type == "button"
            and kind == "mouse"
            and sem in ("left_button", "right_button", "middle_button")
        ):
            control.pop("follow_mouse", None)

    keyboard_button = kind == "keyboard" and control_type == "button" and (
        sem.startswith("combo:") or _valid_key_token(sem)
    )
    pad_button = kind == "pad" and control_type == "button" and sem in PAD_BUTTON_SEMANTICS
    mouse_button = kind == "mouse" and control_type == "button" and sem in (
        "left_button",
        "right_button",
        "middle_button",
    )
    mouse_wheel = kind == "mouse" and control_type == "button" and sem in (
        "wheel_up",
        "wheel_down",
    )
    if control.get("toggle") is True and not (keyboard_button or pad_button or mouse_button):
        control.pop("toggle", None)
    repeat_ms = control.get("repeat_ms")
    if isinstance(repeat_ms, int) and not isinstance(repeat_ms, bool) and repeat_ms > 0:
        if not (keyboard_button or pad_button or mouse_button or mouse_wheel):
            control.pop("repeat_ms", None)


def _apply_device(
    control: dict,
    ctrl: dict,
    control_type: str,
    changed: Optional[Callable[[], None]],
) -> None:
    bind = _ensure_bind(control)
    bind["device"] = ctrl["id"]
    kind = _controller_kind(ctrl)
    semantic = bind.get("semantic")
    if not _semantic_valid_for(kind, control_type, semantic):
        semantic = _default_semantic(kind, control_type)
        bind["semantic"] = semantic
    _normalize_control_for_binding(control, control_type, kind, semantic)
    _notify(changed)


def _apply_semantic(
    control: dict,
    device_id: Optional[str],
    semantic: str,
    changed: Optional[Callable[[], None]],
    *,
    kind: Optional[str] = None,
    control_type: Optional[str] = None,
) -> None:
    if not device_id or not semantic:
        return
    bind = _ensure_bind(control)
    if (kind == "mouse" and semantic == "left_button" and bind.get("semantic") != semantic
            and not control.get("toggle") and not control.get("repeat_ms")):
        control.setdefault("follow_mouse", True)
    bind["device"] = device_id
    bind["semantic"] = semantic
    if kind is not None and control_type is not None:
        _normalize_control_for_binding(control, control_type, kind, semantic)
    _notify(changed)


EXCLUSIVE_INPUTS = {"left_stick", "right_stick", "dpad", "touchpad"}


def occupied_inputs(layers, target_layer, visibility="always", exclude=None):
    return {(c["bind"]["device"], c["bind"]["semantic"])
            for c in _exclusive_controls(layers, target_layer, visibility, exclude)}


def _exclusive_controls(layers, target_layer, visibility, exclude):
    """Use the same simultaneous-visibility rule as the layout loader."""
    target = target_layer.get("visible_when", "always")
    for layer in layers:
        trigger = layer.get("visible_when", "always")
        if trigger.startswith("layer_active:") and target.startswith("layer_active:") and trigger != target:
            continue
        for other in layer.get("controls", []):
            if other is exclude:
                continue
            scene = other.get("visible_when", "always")
            # Automatic layer filters intersect the button filters. A manual
            # layer can coexist with either scene, regardless of its name.
            if {"gui", "camera"} <= {trigger, target, scene, visibility}:
                continue
            bind = _dict_at(other, "bind")
            if bind.get("semantic") in EXCLUSIVE_INPUTS:
                yield other


def _stick_owners(layers, control, device, axis):
    owner = next(l for l in layers if any(c is control for c in l["controls"]))
    return [c for c in _exclusive_controls(layers, owner, control.get("visible_when", "always"), control)
            if c["bind"]["device"] == device and c["bind"]["semantic"] == axis]


def _swap_sticks(a, b):
    # Direction overrides belong to the keyboard mapping, including legacy
    # layouts that store directions directly on the control.
    a["bind"], b["bind"] = b["bind"], a["bind"]
    da, db = a.pop("directions", None), b.pop("directions", None)
    if da is not None:
        b["directions"] = da
    if db is not None:
        a["directions"] = db


def _find_orientation_layers(layout: dict, control: dict) -> list[dict]:
    orientations = layout.get("orientations")
    if not isinstance(orientations, dict):
        return []
    # IDs and UUIDs only need to be unique within one orientation.
    for orient in orientations.values():
        if not isinstance(orient, dict):
            continue
        layers = orient.get("layers", [])
        if any(item is control for layer in layers for item in layer.get("controls", [])):
            return layers
    return []


# ---------------------------------------------------------------------------
# 可视输入选择器
# ---------------------------------------------------------------------------


def _build_mouse_picker(
    control_type: str,
    current_semantic: str,
    on_select: Callable[[str], None],
    unavailable=(),
) -> Gtk.Widget:
    frame = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
    frame.add_css_class("t2k-panels-mouse-frame")
    frame.set_halign(Gtk.Align.CENTER)
    frame.set_size_request(220, -1)

    is_button = control_type == "button"
    is_touchpad = control_type == "touchpad"

    def zone(label: str, semantic: str, enabled: bool, height: int, extra: str = "") -> Gtk.Button:
        button = Gtk.Button()
        button.set_label(label)
        button.add_css_class("t2k-panels-zone")
        if extra:
            button.add_css_class(extra)
        button.set_size_request(-1, height)
        button.set_hexpand(True)
        _set_class(button, "t2k-panels-zone-active", current_semantic == semantic)
        button.set_sensitive(enabled and semantic not in unavailable)
        tooltip = f"{SEMANTIC_LABELS.get(semantic, semantic)} ({semantic})"
        if semantic in unavailable:
            tooltip = tr('当前场景中已有控件使用此输入')
        button.set_tooltip_text(tooltip)
        button.connect("clicked", lambda _b, s=semantic: on_select(s))
        return button

    top = Gtk.Grid()
    top.set_column_spacing(4)
    top.set_row_spacing(4)
    top.set_column_homogeneous(True)
    top.set_hexpand(True)

    left = zone(tr('左键'), "left_button", is_button, 104, "t2k-panels-mouse-left")
    right = zone(tr('右键'), "right_button", is_button, 104, "t2k-panels-mouse-right")
    wheel_up = zone(tr('滚轮↑'), "wheel_up", is_button, 30, "t2k-panels-mouse-wheel")
    middle = zone(tr('中键'), "middle_button", is_button, 38, "t2k-panels-mouse-middle")
    wheel_down = zone(tr('滚轮↓'), "wheel_down", is_button, 30, "t2k-panels-mouse-wheel")

    top.attach(left, 0, 0, 1, 3)
    top.attach(wheel_up, 1, 0, 1, 1)
    top.attach(middle, 1, 1, 1, 1)
    top.attach(wheel_down, 1, 2, 1, 1)
    top.attach(right, 2, 0, 1, 3)
    frame.append(top)

    touchpad = zone(
        tr('触控板区域'),
        "touchpad",
        is_touchpad,
        104,
        "t2k-panels-mouse-pad",
    )
    frame.append(touchpad)
    frame.append(
        _label(
            tr('左/右/中键与滚轮上下为按键；触控板区域用于相对指针输入。'),
            css_class="t2k-panels-muted",
            xalign=0.5,
        )
    )
    return frame


def _build_gamepad_picker(
    skin: str,
    control_type: str,
    current_semantic: str,
    on_select: Callable[[str], None],
    unavailable=(),
) -> Gtk.Widget:
    info = SKIN_LAYOUT.get(skin, SKIN_LAYOUT["xbox"])
    frame = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
    frame.add_css_class("t2k-panels-pad-frame")

    shown: set[str] = set()

    def allowed(semantic: str) -> bool:
        if semantic in unavailable:
            return False
        if control_type == "button":
            return semantic in PAD_BUTTON_SEMANTICS
        if control_type == "joystick":
            return semantic in ("left_stick", "right_stick")
        if control_type == "dpad":
            return semantic in ("dpad", "dpad_up", "dpad_down", "dpad_left", "dpad_right")
        return False

    def zone(
        label: str,
        semantic: str,
        *,
        height: int = 40,
        extra: str = "",
        tooltip: Optional[str] = None,
    ) -> Gtk.Button:
        shown.add(semantic)
        button = Gtk.Button()
        button.set_label(label)
        button.add_css_class("t2k-panels-zone")
        if extra:
            button.add_css_class(extra)
        button.set_size_request(-1, height)
        button.set_hexpand(True)
        _set_class(button, "t2k-panels-zone-active", current_semantic == semantic)
        button.set_sensitive(allowed(semantic))
        if semantic in unavailable:
            tooltip = tr('当前场景中已有控件使用此输入')
        button.set_tooltip_text(
            tooltip or f"{SEMANTIC_LABELS.get(semantic, semantic)} ({semantic})"
        )
        button.connect("clicked", lambda _b, s=semantic: on_select(s))
        return button

    # 肩键 / 扳机
    shoulders = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=6)
    shoulders.set_homogeneous(True)
    shoulders.append(
        zone(
            trf('{0}\n左扳机', info['lt']),
            "left_trigger",
            height=46,
            tooltip=f"{info['lt']} (left_trigger)",
        )
    )
    shoulders.append(
        zone(
            trf('{0}\n左肩键', info['lb']),
            "left_bumper",
            height=46,
            tooltip=f"{info['lb']} (left_bumper)",
        )
    )
    shoulders.append(
        zone(
            trf('{0}\n右肩键', info['rb']),
            "right_bumper",
            height=46,
            tooltip=f"{info['rb']} (right_bumper)",
        )
    )
    shoulders.append(
        zone(
            trf('{0}\n右扳机', info['rt']),
            "right_trigger",
            height=46,
            tooltip=f"{info['rt']} (right_trigger)",
        )
    )
    frame.append(shoulders)

    if info["touchpad"]:
        frame.append(
            zone(
                tr('触控板按下\ntouchpad_click'),
                "touchpad_click",
                height=36,
                tooltip=tr('触控板按下 (touchpad_click)'),
            )
        )

    utility = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=6)
    utility.set_homogeneous(True)
    utility.append(
        zone(info["back"], "back", height=36, tooltip=f"{info['back']} (back)")
    )
    utility.append(
        zone(info["guide"], "guide", height=36, tooltip=f"{info['guide']} (guide)")
    )
    utility.append(
        zone(info["start"], "start", height=36, tooltip=f"{info['start']} (start)")
    )
    if info["mic"]:
        utility.append(
            zone(
                tr('麦克风静音'),
                "mic_mute",
                height=36,
                tooltip="MIC MUTE (mic_mute)",
            )
        )
    if info.get("capture"):
        utility.append(
            zone(
                info["capture"],
                "capture",
                height=36,
                tooltip="CAPTURE (capture)",
            )
        )
    frame.append(utility)

    def stick_module(
        cap_semantic: str,
        click_semantic: str,
        cap_label: str,
        click_label: str,
    ) -> Gtk.Box:
        mod = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=4)
        mod.add_css_class("t2k-panels-stick-module")
        mod.set_hexpand(True)
        cap = zone(
            trf('{0} 摇杆\n模拟轴', cap_label),
            cap_semantic,
            height=54,
            tooltip=trf('{0} 摇杆 ({1})', cap_label, cap_semantic),
        )
        click = zone(
            trf('{0} 按下', click_label),
            click_semantic,
            height=34,
            tooltip=trf('{0} 按下 ({1})', click_label, click_semantic),
        )
        mod.append(cap)
        mod.append(click)
        return mod

    def dpad_module() -> Gtk.Box:
        mod = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=4)
        mod.add_css_class("t2k-panels-dpad-module")
        mod.set_hexpand(True)
        mod.append(_label(tr('D-PAD / 方向键'), css_class="t2k-panels-muted", xalign=0.5))
        grid = Gtk.Grid()
        grid.set_row_spacing(3)
        grid.set_column_spacing(3)
        grid.set_halign(Gtk.Align.CENTER)
        grid.set_column_homogeneous(True)
        grid.set_row_homogeneous(True)
        up = zone("▲", "dpad_up", height=34, tooltip=tr('方向键上 (dpad_up)'))
        left = zone("◀", "dpad_left", height=34, tooltip=tr('方向键左 (dpad_left)'))
        center = zone(tr('八向'), "dpad", height=34, tooltip=tr('方向键八向 (dpad)'))
        right = zone("▶", "dpad_right", height=34, tooltip=tr('方向键右 (dpad_right)'))
        down = zone("▼", "dpad_down", height=34, tooltip=tr('方向键下 (dpad_down)'))
        for button in (up, left, center, right, down):
            button.set_size_request(34, 34)
            button.set_hexpand(False)
        grid.attach(up, 1, 0, 1, 1)
        grid.attach(left, 0, 1, 1, 1)
        grid.attach(center, 1, 1, 1, 1)
        grid.attach(right, 2, 1, 1, 1)
        grid.attach(down, 1, 2, 1, 1)
        mod.append(grid)
        return mod

    def face_module() -> Gtk.Box:
        mod = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=4)
        mod.add_css_class("t2k-panels-face-module")
        mod.set_hexpand(True)
        face = info["face"]
        mod.append(
            _label(
                trf('{0} 面键', SKIN_NAMES.get(skin, skin)),
                css_class="t2k-panels-muted",
                xalign=0.5,
            )
        )
        grid = Gtk.Grid()
        grid.set_row_spacing(3)
        grid.set_column_spacing(3)
        grid.set_halign(Gtk.Align.CENTER)
        grid.set_column_homogeneous(True)
        grid.set_row_homogeneous(True)
        north = zone(
            face["north"], "north", height=38, tooltip=f"{face['north']} (north)"
        )
        west = zone(
            face["west"], "west", height=38, tooltip=f"{face['west']} (west)"
        )
        east = zone(
            face["east"], "east", height=38, tooltip=f"{face['east']} (east)"
        )
        south = zone(
            face["south"], "south", height=38, tooltip=f"{face['south']} (south)"
        )
        for button in (north, west, east, south):
            button.set_size_request(38, 38)
            button.set_hexpand(False)
        grid.attach(north, 1, 0, 1, 1)
        grid.attach(west, 0, 1, 1, 1)
        grid.attach(east, 2, 1, 1, 1)
        grid.attach(south, 1, 2, 1, 1)
        mod.append(grid)
        return mod

    left_stick = stick_module("left_stick", "left_stick_click", "L", "L3")
    right_stick = stick_module("right_stick", "right_stick_click", "R", "R3")
    dpad = dpad_module()
    face = face_module()

    main = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
    main.set_homogeneous(True)
    left_col = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=6)
    left_col.set_hexpand(True)
    if info["ps_layout"]:
        left_col.append(dpad)
        left_col.append(left_stick)
    else:
        left_col.append(left_stick)
        left_col.append(dpad)
    right_col = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=6)
    right_col.set_hexpand(True)
    right_col.append(face)
    right_col.append(right_stick)
    main.append(left_col)
    main.append(right_col)
    frame.append(main)

    # 当前布局没有单独绘制、但语义表仍支持的按键，保证全部可选取。
    all_allowed = (
        PAD_BUTTON_SEMANTICS
        if control_type == "button"
        else frozenset(("left_stick", "right_stick"))
        if control_type == "joystick"
        else frozenset(("dpad", "dpad_up", "dpad_down", "dpad_left", "dpad_right"))
        if control_type == "dpad"
        else frozenset()
    )
    missing = sorted(all_allowed - shown)
    if missing:
        frame.append(_separator())
        frame.append(_label(tr('兼容动作'), css_class="t2k-panels-muted"))
        compat = Gtk.Grid()
        compat.set_column_spacing(5)
        compat.set_row_spacing(5)
        compat.set_column_homogeneous(True)
        for idx, semantic in enumerate(missing):
            label = f"{SEMANTIC_LABELS.get(semantic, semantic)}\n{semantic}"
            compat.attach(zone(label, semantic, height=42), idx % 2, idx // 2, 1, 1)
        frame.append(compat)

    return frame


def _build_keyboard_picker(
    control: dict,
    control_type: str,
    ensure_device: Callable[[], Optional[dict]],
    current_semantic: str,
    state: dict,
    changed: Optional[Callable[[], None]],
    on_select: Callable[[str], None],
    render: Callable[[], None],
) -> Gtk.Widget:
    frame = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=7)
    frame.add_css_class("t2k-panels-keyboard-frame")

    is_button = control_type == "button"
    is_direction_control = control_type in ("joystick", "dpad")

    def apply_direction_pick(index: int, token: str) -> None:
        ctrl = ensure_device()
        if ctrl is None:
            state["status"] = tr('无法创建或复用键盘设备。')
            render()
            return
        bind = _ensure_bind(control)
        bind["device"] = ctrl["id"]
        if not _semantic_valid_for("keyboard", control_type, bind.get("semantic")):
            bind["semantic"] = "wasd"
        dirs = _effective_directions(control, bind.get("semantic"))
        # 保证存储的 directions 始终是四个有效键名。
        for i in range(4):
            if not _valid_key_token(dirs[i]):
                dirs[i] = DEFAULT_DIRECTIONS[i]
        dirs[index] = _canonical_key_token(token)
        _write_directions(control, bind, dirs)
        state["direction_target"] = None
        state["status"] = None
        _notify(changed)
        render()

    def toggle_combo_key(token: str) -> None:
        keys = list(state.get("combo_keys") or [])
        canonical = _canonical_key_token(token)
        if canonical in keys:
            keys.remove(canonical)
        elif len(keys) < 4:
            keys.append(canonical)
        else:
            state["status"] = tr('组合键最多选择 4 个键。')
            render()
            return
        state["combo_keys"] = keys
        if 2 <= len(keys) <= 4:
            ctrl = ensure_device()
            if ctrl is None:
                state["status"] = tr('无法创建或复用键盘设备。')
            else:
                state["status"] = None
                _apply_semantic(control, ctrl["id"], _combo_semantic(keys), changed,
                                kind="keyboard", control_type=control_type)
        else:
            state["status"] = tr('组合键至少需要 2 个键，当前配置保持不变。')
        render()

    if is_direction_control:
        top_card = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=5)
        top_card.add_css_class("t2k-panels-section")
        top_card.append(_label(tr('方向输入'), css_class="t2k-panels-section-title"))
        top_card.append(
            _label(
                (tr('从落指点滑动控制方向。') if control_type == "joystick" else tr('点按箭头直接触发方向。'))
                + tr('选中一个方向后，点下方键盘重新绑定。'),
                css_class="t2k-panels-muted",
            )
        )
        dirs = _effective_directions(control, current_semantic)
        dir_row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=4)
        dir_row.set_homogeneous(True)
        target = state.get("direction_target")
        for idx, name in enumerate(DIRECTION_NAMES):
            key = dirs[idx] if idx < len(dirs) else ""
            shown_key = _key_display(key) if key else tr('未设置')
            button = _chip(
                f"{name}\n{shown_key}",
                active=(target == idx),
                on_click=lambda i=idx: _set_direction_target(state, i, render),
                tooltip=trf('选择「{0}」方向对应的键盘按键', name),
            )
            button.set_size_request(-1, 48)
            dir_row.append(button)
        top_card.append(dir_row)

        if target is not None:
            top_card.append(
                _label(
                    trf('请在下方键盘为「{0}」方向选择按键。', DIRECTION_NAMES[target]),
                    css_class="t2k-panels-note",
                )
            )
            cancel = _chip(
                tr('取消选择'),
                on_click=lambda: _cancel_direction_target(state, render),
            )
            top_card.append(cancel)
        else:
            preset = _chip(
                tr('恢复 WASD（上 W / 下 S / 左 A / 右 D）'),
                on_click=lambda: _apply_wasd_preset(control, ensure_device, state, changed, render),
                tooltip="directions = [w, s, a, d]，semantic = wasd",
            )
            top_card.append(preset)
        frame.append(top_card)

    if is_button:
        mode_row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=5)
        mode_row.set_homogeneous(True)
        combo_mode = bool(state.get("combo_mode"))

        def set_mode(combo: bool) -> None:
            if combo == bool(state.get("combo_mode")):
                return
            state["combo_mode"] = combo
            state["status"] = None
            if combo:
                parsed = _parse_combo(current_semantic)
                if parsed:
                    state["combo_keys"] = parsed
                elif _valid_key_token(current_semantic):
                    state["combo_keys"] = [_canonical_key_token(current_semantic)]
                else:
                    state["combo_keys"] = []
            else:
                state["combo_keys"] = []
            render()

        mode_row.append(
            _chip(tr('单键'), active=not combo_mode, on_click=lambda: set_mode(False))
        )
        mode_row.append(
            _chip(
                tr('组合键'),
                active=combo_mode,
                on_click=lambda: set_mode(True),
                tooltip=tr('2 至 4 个键，使用 combo:键1+键2 形式'),
            )
        )
        frame.append(mode_row)

        if combo_mode:
            keys = list(state.get("combo_keys") or [])
            selected_text = " + ".join(_key_display(k) for k in keys) if keys else tr('尚未选择按键')
            combo_note = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=6)
            combo_note.set_hexpand(True)
            combo_note.append(_label(trf('组合键：{0}', selected_text), hexpand=True))
            clear = _chip(
                tr('清空'),
                on_click=lambda: _clear_combo_selection(state, render),
            )
            clear.set_hexpand(False)
            combo_note.append(clear)
            frame.append(combo_note)
            frame.append(
                _label(
                    tr('点按下方键盘选择 2 至 4 个键；达到 2 个键后立即写入 combo: 语义。'),
                    css_class="t2k-panels-muted",
                )
            )

    status = state.get("status")
    if status:
        frame.append(_label(status, css_class="t2k-panels-note"))

    direction_target = state.get("direction_target")
    dirs_now = _effective_directions(control, current_semantic) if is_direction_control else []
    combo_keys = set(state.get("combo_keys") or [])
    canonical_current = _canonical_key_token(current_semantic) if isinstance(current_semantic, str) else ""

    def setup(button, token):
        if direction_target is not None:
            enabled = True
        elif is_direction_control:
            enabled = token in dirs_now
        elif is_button:
            enabled = True
        else:
            enabled = False

        if direction_target is not None and is_direction_control:
            active = dirs_now[direction_target] == token
        elif is_button and state.get("combo_mode"):
            active = token in combo_keys
        elif current_semantic == "wasd":
            active = token in dirs_now
        else:
            active = canonical_current == token

        button.set_sensitive(enabled)
        _set_class(button, "t2k-panels-key-active", active)
        if direction_target is not None and is_direction_control:
            button.connect(
                "clicked",
                lambda _b, t=token, i=direction_target: apply_direction_pick(i, t),
            )
        elif is_button and state.get("combo_mode"):
            button.connect("clicked", lambda _b, t=token: toggle_combo_key(t))
        elif is_direction_control:
            if token in dirs_now:
                button.connect("clicked", lambda _b, i=dirs_now.index(token):
                               _set_direction_target(state, i, render))
        else:
            button.connect("clicked", lambda _b, t=token: on_select(t))

    frame.append(_keyboard_grid(setup))
    return frame


def _keyboard_grid(setup: Callable[[Gtk.Button, str], None]) -> Gtk.Widget:
    rows_scroll = Gtk.ScrolledWindow()
    rows_scroll.set_policy(Gtk.PolicyType.AUTOMATIC, Gtk.PolicyType.NEVER)
    rows_scroll.set_hexpand(True)
    rows_scroll.set_min_content_width(0)
    if hasattr(rows_scroll, "set_propagate_natural_width"):
        rows_scroll.set_propagate_natural_width(False)
    rows_box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=3)
    rows_box.set_hexpand(True)

    for row_def in KEY_ROWS:
        row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=3)
        has_space = any(token == "space" for token, _ in row_def)
        row.set_homogeneous(not has_space)
        for token, display in row_def:
            button = Gtk.Button()
            button.set_label(display)
            button.add_css_class("t2k-panels-key")
            button.set_hexpand((not has_space) or token == "space")
            button.set_size_request(-1, 37)
            button.set_tooltip_text(f"{display}（{token}）")

            setup(button, token)
            row.append(button)
        rows_box.append(row)

    rows_scroll.set_child(rows_box)
    return rows_scroll


def key_sender(send: Callable[[str], None]) -> Gtk.Widget:
    """One-shot keyboard picker with no document bindings."""
    box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=10)
    _install_css(box)
    tabs = Gtk.Box(homogeneous=True, spacing=6)
    single = Gtk.ToggleButton(label=tr('单键'))
    combo = Gtk.ToggleButton(label=tr('组合键'))
    combo.set_group(single)
    single.set_active(True)
    tabs.append(single)
    tabs.append(combo)
    box.append(tabs)
    hint = _label(tr('点按一个键，发送一次并返回游戏。'))
    box.append(hint)
    selected = []
    buttons = {}
    actions = Gtk.Box(spacing=6)
    clear = Gtk.Button(label=tr('清空'))
    submit = Gtk.Button(label=tr('发送组合键'), hexpand=True)
    submit.add_css_class("suggested-action")
    actions.append(clear)
    actions.append(submit)
    actions.set_visible(False)

    def update():
        for token, key in buttons.items():
            _set_class(key, "t2k-panels-key-active", token in selected)
            key.set_sensitive(len(selected) < 4 or token in selected)
        submit.set_sensitive(len(selected) >= 2)
        clear.set_sensitive(bool(selected))
        actions.set_visible(combo.get_active())
        if combo.get_active():
            names = " + ".join(_key_display(token) for token in selected)
            hint.set_label(names or tr('按顺序选择 2 到 4 个键，再点一次可取消选择。'))
        else:
            hint.set_label(tr('点按一个键，发送一次并返回游戏。'))

    def reset(_button):
        selected.clear()
        update()

    def pick(_button, token):
        if not combo.get_active():
            send(token)
        elif token in selected:
            selected.remove(token)
        elif len(selected) < 4:
            selected.append(token)
        update()

    def setup(button, token):
        buttons[token] = button
        button.connect("clicked", pick, token)

    combo.connect("toggled", reset)
    clear.connect("clicked", reset)
    submit.connect("clicked", lambda _b: send(_combo_semantic(selected)))
    box.append(actions)
    mouse = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=4, homogeneous=True)
    for token, label in (
        ("left_button", tr('左键')),
        ("right_button", tr('右键')),
        ("middle_button", tr('中键')),
        ("wheel_up", tr('滚轮↑')),
        ("wheel_down", tr('滚轮↓')),
    ):
        button = Gtk.Button(label=label)
        button.add_css_class("t2k-panels-key")
        button.set_size_request(-1, 37)
        button.set_tooltip_text(f"{label}（mouse:{token}）")
        button.connect("clicked", lambda _b, t=token: send("mouse:" + t))
        mouse.append(button)
    box.append(mouse)
    box.append(_keyboard_grid(setup))
    return box


def _set_direction_target(state: dict, index: int, render: Callable[[], None]) -> None:
    state["direction_target"] = index
    state["status"] = None
    render()


def _cancel_direction_target(state: dict, render: Callable[[], None]) -> None:
    state["direction_target"] = None
    state["status"] = None
    render()


def _clear_combo_selection(state: dict, render: Callable[[], None]) -> None:
    state["combo_keys"] = []
    state["status"] = tr('已清空组合选择；点击键盘重新选择至少 2 个键。')
    render()


def _apply_wasd_preset(
    control: dict,
    ensure_device: Callable[[], Optional[dict]],
    state: dict,
    changed: Optional[Callable[[], None]],
    render: Callable[[], None],
) -> None:
    ctrl = ensure_device()
    if ctrl is None:
        state["status"] = tr('无法创建或复用键盘设备。')
        render()
        return
    bind = _ensure_bind(control)
    bind["device"] = ctrl["id"]
    bind["semantic"] = "wasd"
    _write_directions(control, bind, list(DEFAULT_DIRECTIONS))
    _normalize_control_for_binding(control, _control_type(control), "keyboard", "wasd")
    state["direction_target"] = None
    state["status"] = None
    _notify(changed)
    render()



# ---------------------------------------------------------------------------
# 绑定面板
# ---------------------------------------------------------------------------


def binding_panel(
    layout: dict,
    control: dict,
    changed: Optional[Callable[[], None]] = None,
    *,
    properties: Optional[Gtk.Box] = None,
) -> Gtk.Widget:
    """Keep the visual picker separate from the canvas properties."""
    root = _root_box(min_width=400)
    if not isinstance(layout, dict) or not isinstance(control, dict):
        root.append(_label(tr('无效的控件数据。'), css_class="t2k-panels-error"))
        return root

    control_type = _control_type(control)
    control_id = control.get("id") if isinstance(control.get("id"), str) else tr('未命名')
    type_label = CONTROL_TYPE_LABELS.get(control_type, control_type)

    details = properties if properties is not None else root

    # 显示与标签
    display_card, display_body = _section(tr('显示'))
    label_value = control.get("label")
    if not isinstance(label_value, str):
        label_value = control_id if control_id != tr('未命名') else ""

    updating_label = False

    def on_label_change(text: str, entry: Gtk.Entry) -> None:
        nonlocal updating_label
        if updating_label:
            return
        # Keep the entry and the saved label identical, including pasted CJK.
        too_long = _utf8_len(text) > 95
        if too_long:
            text = text.encode("utf-8")[:95].decode("utf-8", "ignore")
            updating_label = True
            try:
                entry.set_text(text)
                entry.set_position(-1)
            finally:
                updating_label = False
        label_limit.set_visible(too_long)
        if control.get("label") != text:
            control.pop("auto_label", None)
            control["label"] = text
            _notify(changed)

    label_box, label_entry = _entry_row(
        tr('显示标签'),
        label_value,
        tr('例如 MOVE、A、菜单'),
        on_label_change,
        subtitle=tr('最多 95 字节（UTF-8）'),
    )
    label_limit = _label(tr('已截取到 95 字节，超出部分未保留。'), css_class="t2k-panels-note")
    label_limit.set_visible(False)
    display_body.append(label_box)
    display_body.append(label_limit)

    def refresh_caption():
        nonlocal updating_label
        if not control.get("auto_label"):
            return
        sync_button_label(layout, control)
        value = control.get("label", "")
        label_limit.set_visible(False)
        if label_entry.get_text() != value:
            updating_label = True
            try:
                label_entry.set_text(value)
            finally:
                updating_label = False

    if control_type == "button":
        def use_default_label():
            control["auto_label"] = True
            refresh_caption()
            _notify(changed)
        display_body.append(_chip(tr('跟随绑定显示键名'), on_click=use_default_label))

    current_visibility = control.get("visible_when")
    if current_visibility not in ("always", "gui", "camera"):
        current_visibility = "always"

    def set_visibility(value: str) -> Optional[bool]:
        visibility_warning.set_visible(False)
        if control.get("visible_when", "always") != value:
            bind = _dict_at(control, "bind")
            layers = _find_orientation_layers(layout, control)
            layer = next((l for l in layers if any(c is control for c in l.get("controls", []))), {})
            layer_scene = layer.get("visible_when")
            if layer_scene in ("camera", "gui") and value not in ("always", layer_scene):
                visibility_warning.set_text(tr('此图层仅在另一场景显示，请先调整图层。'))
                visibility_warning.set_visible(True)
                return False
            if (bind.get("device"), bind.get("semantic")) in occupied_inputs(layers, layer, value, control):
                visibility_warning.set_text(tr('同一场景已占用该输入，请先更换绑定。'))
                visibility_warning.set_visible(True)
                return False
            control["visible_when"] = value
            _notify(changed)
            if control_type in ("joystick", "dpad", "touchpad"):
                render_picker()
        return True

    display_body.append(_label(tr('显示条件')))
    display_body.append(
        _segmented(
            (("always", tr('始终')), ("gui", tr('仅 GUI')), ("camera", tr('仅相机'))),
            current_visibility,
            set_visibility,
            tooltips={
                "always": tr('任何模式下都显示'),
                "gui": tr('仅在 GUI 模式显示'),
                "camera": tr('仅在相机模式显示'),
            },
        )
    )
    visibility_warning = _label(tr('同一场景已占用该输入，请先更换绑定。'), css_class="t2k-panels-error")
    visibility_warning.set_visible(False)
    display_body.append(visibility_warning)
    details.append(display_card)
    _append_control_tuning(control, control_type, details, changed)

    # 绑定区域
    bind_card, bind_body = _section(tr('输入绑定'))
    root.append(bind_card)

    if control.get("action") == "toggle_gui":
        bind_body.append(
            _label(
                tr('固定键：显示或隐藏 overlay 控件。默认名称为 GUI，长方形、四圆角不可更改，不可拖动。'),
                css_class="t2k-panels-note",
            )
        )
        return root

    if control_type == "layer_switch_button":
        bind_body.append(
            _label(
                tr('图层切换按钮不需要输入设备绑定，仅选择目标图层。'),
                css_class="t2k-panels-muted",
            )
        )
        layers = _find_orientation_layers(layout, control)
        current_target = control.get("target_layer")
        if layers:
            layer_ids = [l.get("id") for l in layers if isinstance(l.get("id"), str)]
            if current_target not in layer_ids and layer_ids:
                current_target = layer_ids[0]

            target_buttons = {}

            def set_target_layer(layer_id: str) -> None:
                for lid, widget in target_buttons.items():
                    _set_class(widget, "t2k-panels-chip-active", lid == layer_id)
                if control.get("target_layer") == layer_id and "bind" not in control and "action" not in control:
                    return
                control["target_layer"] = layer_id
                control.pop("bind", None)
                control.pop("action", None)
                _clear_directions(control)
                control.pop("toggle", None)
                control.pop("follow_mouse", None)
                control.pop("repeat_ms", None)
                _notify(changed)

            layer_grid = Gtk.Grid()
            layer_grid.set_column_spacing(5)
            layer_grid.set_row_spacing(5)
            layer_grid.set_column_homogeneous(True)
            for idx, layer in enumerate(layers):
                lid = layer.get("id")
                if not isinstance(lid, str) or not lid:
                    continue
                vis = layer.get("visible_when")
                sub = tr('始终') if vis == "always" or not vis else str(vis)
                button = _chip(
                    f"{lid}\n{sub}",
                    active=(lid == current_target),
                    on_click=lambda x=lid: set_target_layer(x),
                )
                button.set_size_request(-1, 48)
                target_buttons[lid] = button
                layer_grid.attach(button, idx % 2, idx // 2, 1, 1)
            bind_body.append(layer_grid)
        else:
            bind_body.append(
                _entry_row(
                    tr('目标图层 ID'),
                    current_target if isinstance(current_target, str) else "",
                    tr('例如 gui'),
                    lambda text, entry: _on_target_layer_entry(control, text, entry, changed),
                )[0]
            )
        return root

    bind = _dict_at(control, "bind")
    existing_device = bind.get("device") if isinstance(bind.get("device"), str) else None
    existing_semantic = bind.get("semantic") if isinstance(bind.get("semantic"), str) else ""
    existing_ctrl = _find_controller(layout, existing_device)
    usbip_reason = _usbip_disabled_reason()

    def busy(device_id):
        layers = _find_orientation_layers(layout, control)
        layer = next((l for l in layers if any(c is control for c in l.get("controls", []))), {})
        return {key for dev, key in occupied_inputs(
            layers, layer, control.get("visible_when", "always"), control) if dev == device_id}

    initial_variant = _select_initial_variant(layout, control_type, existing_ctrl, usbip_reason)
    actions: dict[str, Gtk.Button] = {}
    state: dict[str, Any] = {
        "variant": initial_variant,
        "variant_device_ids": {},
        "direction_target": None,
        "combo_mode": existing_semantic.startswith("combo:"),
        "combo_keys": _parse_combo(existing_semantic),
        "status": None,
    }
    if existing_device and _controller_matches_variant(existing_ctrl, initial_variant):
        state["variant_device_ids"][initial_variant] = existing_device

    def ensure_selected_device() -> Optional[dict]:
        variant_key = state.get("variant")
        entry = _variant_entry(variant_key)
        if entry is None:
            state["status"] = tr('无效的输入设备类型。')
            return None
        _key, _label_text, kind, backend, requires_usbip = entry
        if requires_usbip and usbip_reason:
            state["status"] = trf('USB/IP 不可用：{0}', usbip_reason)
            return None
        if not _device_compatible(_controller_kind({"type": kind}), control_type):
            state["status"] = tr('所选设备类型不适用于当前控件。')
            return None
        # 已有同型号多设备时优先保留当前控件绑定的具体设备。
        bind_now = _dict_at(control, "bind")
        bound_id = bind_now.get("device") if isinstance(bind_now.get("device"), str) else None
        bound_ctrl = _find_controller(layout, bound_id)
        if bound_ctrl is not None and _controller_matches_variant(bound_ctrl, variant_key):
            state["variant_device_ids"][variant_key] = bound_id
            return bound_ctrl
        remembered = state.get("variant_device_ids", {}).get(variant_key)
        remembered_ctrl = _find_controller(layout, remembered)
        if remembered_ctrl is not None and _controller_matches_variant(remembered_ctrl, variant_key):
            return remembered_ctrl
        ctrl = ensure_controller(layout, kind, backend)
        if ctrl is None:
            state["status"] = tr('无法新增设备：已达 8 个控制器上限，或当前环境不支持 USB/IP。')
            return None
        state["variant_device_ids"][variant_key] = ctrl.get("id")
        return ctrl

    def selected_target_device() -> Optional[dict]:
        variant_key = state.get("variant")
        bind_now = _dict_at(control, "bind")
        bound_id = bind_now.get("device") if isinstance(bind_now.get("device"), str) else None
        bound_ctrl = _find_controller(layout, bound_id)
        if bound_ctrl is not None and _controller_matches_variant(bound_ctrl, variant_key):
            return bound_ctrl
        remembered = state.get("variant_device_ids", {}).get(variant_key)
        remembered_ctrl = _find_controller(layout, remembered)
        if remembered_ctrl is not None and _controller_matches_variant(remembered_ctrl, variant_key):
            return remembered_ctrl
        return _find_controller_for_variant(layout, variant_key)

    # 动作与设备绑定互斥（仅 button 支持）
    if control_type == "button":
        def set_action_mode(mode: str) -> None:
            state["status"] = None
            if mode == "device":
                if isinstance(control.get("action"), str) or "bind" not in control:
                    ctrl = ensure_selected_device()
                    if ctrl is not None:
                        _apply_device(control, ctrl, control_type, changed)
            else:
                control["action"] = mode
                control.pop("bind", None)
                if mode.startswith("edit_"):
                    control.pop("swipe", None)
                control.pop("draggable", None)
                _normalize_control_for_binding(control, control_type, "session", mode)
                _notify(changed)
            state["direction_target"] = None
            render_picker()

        grid = Gtk.Grid(column_spacing=5, row_spacing=5, column_homogeneous=True)
        for i, (mode, title) in enumerate((("device", tr('设备按键')),
                                            ("edit_layout", tr('控件编辑')),
                                            ("edit_settings", tr('布局编辑')),
                                            ("exit_session", exit_title()))):
            actions[mode] = _chip(title, on_click=lambda m=mode: set_action_mode(m))
            grid.attach(actions[mode], i % 2, i // 2, 1, 1)
        action_box = Gtk.Expander(label=tr('会话动作与设备按键'))
        action_box.set_child(grid)
        action_box.set_expanded(bool(control.get("action")))
        root.append(action_box)

    variant_host = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=4)
    bind_body.append(variant_host)
    usbip_note = _label(
        trf('USB/IP 不可用：{0}。已灰显 Xbox 360 (USB/IP)、DualShock、DualSense、Switch Pro。', usbip_reason),
        css_class="t2k-panels-note",
    )
    usbip_note.set_visible(bool(usbip_reason))
    bind_body.append(usbip_note)

    picker_host = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=7)
    bind_body.append(picker_host)

    def choose_variant(key: str) -> None:
        if key == state.get("variant"):
            return
        entry = _variant_entry(key)
        if entry is None:
            return
        if entry[4] and usbip_reason:
            return
        if not _device_compatible(_controller_kind({"type": entry[2]}), control_type):
            return
        state["variant"] = key
        state["direction_target"] = None
        state["status"] = None
        render_picker()

    def render_picker() -> None:
        refresh_caption()
        _clear_box(variant_host)
        _clear_box(picker_host)

        raw_action = control.get("action")
        action = raw_action if isinstance(raw_action, str) and raw_action else "device"
        if action == "exit":
            action = "exit_session"
        for mode, button in actions.items():
            _set_class(button, "t2k-panels-chip-active", action == mode)

        variant_key = state.get("variant")
        entry = _variant_entry(variant_key)
        variants_grid = Gtk.Grid(column_spacing=4, row_spacing=4, column_homogeneous=True)
        for idx, (key, label, kind, backend, requires_usbip) in enumerate(DEVICE_VARIANTS):
            ctrl_kind = _controller_kind({"type": kind})
            incompatible = not _device_compatible(ctrl_kind, control_type)
            blocked = requires_usbip and bool(usbip_reason)
            tip = trf('{0} · 类型={1}，后端={2}', label, kind, backend)
            if blocked:
                tip += trf('；USB/IP 已禁用：{0}', usbip_reason)
            elif incompatible:
                tip += tr('；不适用于当前控件类型')
            button = _chip(
                label,
                active=(variant_key == key),
                sensitive=not (blocked or incompatible),
                on_click=lambda k=key: choose_variant(k),
                tooltip=tip,
            )
            variants_grid.attach(button, idx % 3, idx // 3, 1, 1)
        variant_host.append(variants_grid)

        bind_now = _dict_at(control, "bind")
        device_id = bind_now.get("device") if isinstance(bind_now.get("device"), str) else None
        ctrl = _find_controller(layout, device_id)
        kind = _controller_kind(ctrl) if ctrl is not None else "unknown"
        semantic = bind_now.get("semantic") if isinstance(bind_now.get("semantic"), str) else ""

        if ctrl is not None and kind == "pad":
            sem_text = _pad_caption(ctrl.get("type"), semantic)
        elif ctrl is not None:
            sem_text = _semantic_label(kind, semantic)
        else:
            sem_text = _semantic_label("unknown", semantic) if semantic else tr('未绑定')

        summary = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=6)
        summary.set_hexpand(True)
        if ctrl is not None and device_id:
            summary_text = trf('当前绑定：{0} · {1} · {2}', device_id, _controller_variant_label(ctrl), sem_text)
        elif semantic:
            summary_text = trf('当前绑定：{0} · {1}', device_id or tr('未选择'), sem_text)
        else:
            summary_text = tr('当前未绑定；点按下方可视按键会自动创建或复用设备。')
        summary.append(_label(summary_text, hexpand=True))
        if not raw_action:
            picker_host.append(summary)

        if isinstance(raw_action, str) and raw_action:
            if raw_action in ("exit_session", "exit"):
                action_note = trf('{0}。触发后需再次确认。', exit_title())
            else:
                name = {"edit_layout": tr('控件编辑'),
                        "edit_settings": tr('布局编辑')}
                action_note = trf('当前动作：{0}。点按下方可视按键可改为设备绑定。', name.get(raw_action, raw_action))
            picker_host.append(_label(action_note, css_class="t2k-panels-note"))

        if entry is None:
            picker_host.append(_label(tr('请选择输入设备类型。'), css_class="t2k-panels-muted"))
            return
        _key, _label_text, entry_kind, entry_backend, requires_usbip = entry
        if requires_usbip and usbip_reason:
            picker_host.append(_label(
                trf('USB/IP 不可用：{0}。当前设备组合已灰显，请选择键盘、鼠标或 Xbox 360 (uinput)。', usbip_reason),
                css_class="t2k-panels-note",
            ))
            return
        controller_kind = _controller_kind({"type": entry_kind})
        if not _device_compatible(controller_kind, control_type):
            picker_host.append(_label(tr('所选设备类型不适用于当前控件。'), css_class="t2k-panels-note"))
            return

        target_ctrl = selected_target_device()
        target_id = target_ctrl.get("id") if target_ctrl is not None else None

        if control_type == "joystick" and controller_kind == "pad":
            # Axis clicks (L3/R3) are buttons. A joystick only binds an axis.
            layers = _find_orientation_layers(layout, control)
            axes = Gtk.Box(spacing=6, homogeneous=True)
            picker_host.append(axes)
            prompt = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=6)
            picker_host.append(prompt)

            def pick_axis(axis):
                owners = _stick_owners(layers, control, target_id, axis) if target_id else []
                if not owners:
                    select_semantic(axis)
                    return
                _clear_box(prompt)
                names = "、".join(c["id"] for c in owners)
                prompt.append(_label(trf('{0}已由 {1} 使用。', SEMANTIC_LABELS[axis], names)))
                old = control["bind"]
                if len(owners) == 1 and not any(c is not control for c in
                        _stick_owners(layers, owners[0], old["device"], old["semantic"])):
                    def swap():
                        _swap_sticks(control, owners[0])
                        _notify(changed)
                        render_picker()
                    previous = SEMANTIC_LABELS.get(old["semantic"], old["semantic"])
                    prompt.append(_chip(trf('交换绑定，{0} 改用{1}', names, previous), on_click=swap))

                def independent():
                    pad = ensure_controller(layout, entry_kind, entry_backend, extra_pad=True)
                    if pad:
                        _apply_semantic(control, pad["id"], axis, changed, kind="pad", control_type="joystick")
                        render_picker()
                    else:
                        prompt.append(_label(tr('无法再添加手柄，请检查设备上限。')))
                prompt.append(_chip(tr('保留原绑定，另用一个虚拟手柄'), on_click=independent))

            for axis in ("left_stick", "right_stick"):
                axes.append(_chip(SEMANTIC_LABELS[axis], on_click=lambda a=axis: pick_axis(a),
                                  active=target_id == device_id and semantic == axis))

        def select_semantic(semantic_value: str) -> None:
            if state.get("direction_target") is not None:
                return
            if not _semantic_valid_for(controller_kind, control_type, semantic_value):
                return
            ctrl_for_bind = ensure_selected_device()
            if ctrl_for_bind is None:
                render_picker()
                return
            state["status"] = None
            if controller_kind == "keyboard" and control_type == "button":
                if semantic_value.startswith("combo:"):
                    state["combo_mode"] = True
                    state["combo_keys"] = _parse_combo(semantic_value)
                elif not state.get("combo_mode"):
                    state["combo_keys"] = []
            _apply_semantic(control, ctrl_for_bind["id"], semantic_value, changed,
                            kind=controller_kind, control_type=control_type)
            render_picker()

        if state.get("status") and controller_kind != "keyboard":
            picker_host.append(_label(state["status"], css_class="t2k-panels-note"))

        if controller_kind == "pad":
            if control_type == "joystick":
                return
            picker_host.append(
                _build_gamepad_picker(
                    entry_kind,
                    control_type,
                    semantic if target_id == device_id else "",
                    select_semantic,
                    unavailable=busy(target_id),
                )
            )
        elif controller_kind == "mouse":
            picker_host.append(
                _build_mouse_picker(
                    control_type, semantic, select_semantic, unavailable=busy(target_id)
                )
            )
        elif controller_kind == "keyboard":
            picker_host.append(
                _build_keyboard_picker(
                    control,
                    control_type,
                    ensure_selected_device,
                    semantic,
                    state,
                    changed,
                    select_semantic,
                    render_picker,
                )
            )

    render_picker()
    _connect_map_refresh(root, render_picker)

    return root


def _on_target_layer_entry(
    control: dict,
    text: str,
    entry: Gtk.Entry,
    changed: Optional[Callable[[], None]],
) -> None:
    if not text or _utf8_len(text) > 63:
        _set_class(entry, "t2k-panels-invalid", True)
        return
    _set_class(entry, "t2k-panels-invalid", False)
    if control.get("target_layer") != text:
        control["target_layer"] = text
        control.pop("bind", None)
        control.pop("action", None)
        _clear_directions(control)
        control.pop("toggle", None)
        control.pop("follow_mouse", None)
        control.pop("repeat_ms", None)
        _notify(changed)


def _append_control_tuning(
    control: dict,
    control_type: str,
    root: Gtk.Box,
    changed: Optional[Callable[[], None]],
) -> None:
    if control_type == "touchpad":
        return
    card, body = _section(tr('控制参数'))

    def set_number(key: str, value: float | int, lo: float, hi: float, digits: int = 2) -> None:
        val = max(lo, min(hi, float(value)))
        out: float | int = int(round(val)) if digits == 0 else round(val, digits)
        if control.get(key) != out:
            control[key] = out
            _notify(changed)

    if control_type == "joystick":
        sensitivity = _as_float(control.get("sensitivity"), 1.0, 0.1, 4.0)
        body.append(
            _number_row(
                tr('手柄摇杆灵敏度'),
                sensitivity,
                0.1,
                4.0,
                0.05,
                2,
                lambda v: set_number("sensitivity", v, 0.1, 4.0, 2),
                subtitle=tr('0.1 .. 4.0，键盘方向不使用模拟轴灵敏度'),
            )
        )

    if control_type in ("joystick", "dpad"):
        default_deadzone = 0.30 if control_type == "dpad" else 0.08
        deadzone = _as_float(control.get("deadzone"), default_deadzone, 0.0, 0.9)
        hysteresis = _as_float(control.get("hysteresis_deg"), 12.0, 0.0, 45.0)
        body.append(
            _number_row(
                tr('死区'),
                deadzone,
                0.0,
                0.9,
                0.01,
                2,
                lambda v: set_number("deadzone", v, 0.0, 0.9, 2),
                subtitle="0 .. 0.9",
            )
        )
        body.append(
            _number_row(
                tr('方向迟滞（度）'),
                hysteresis,
                0.0,
                45.0,
                1.0,
                1,
                lambda v: set_number("hysteresis_deg", v, 0.0, 45.0, 1),
                subtitle="0 .. 45°",
            )
        )

    if control_type in ("button", "layer_switch_button"):
        body.append(_number_row(
            tr('滑动触发距离'), _as_float(control.get("deadzone"), 0.08, 0.0, 0.9),
            0.0, 0.9, 0.01, 2, lambda v: set_number("deadzone", v, 0, 0.9),
            subtitle=tr('开启滑动触发后生效，0.08 表示屏幕短边的 8%'),
        ))
        slip = _as_float(control.get("slip_margin"), 0.04, 0.0, 0.5)
        body.append(
            _number_row(
                tr('滑出取消边距'),
                slip,
                0.0,
                0.5,
                0.01,
                2,
                lambda v: set_number("slip_margin", v, 0.0, 0.5, 2),
                subtitle=tr('0 .. 0.5（相对短边）'),
            )
        )

    if body.get_first_child() is not None:
        root.append(card)



# ---------------------------------------------------------------------------
# 设置面板
# ---------------------------------------------------------------------------


def _gesture_effective_defaults(layout: dict, scope: str) -> dict[str, Any]:
    gestures = _dict_at(layout, "gestures")
    raw = gestures.get(scope)
    obj = raw if isinstance(raw, dict) else {}
    if isinstance(raw, dict):
        enabled = _as_bool(obj.get("enabled"), True)
        tap = obj.get("tap") if obj.get("tap") in ("left", "right", "none") else "none"
        hold = obj.get("hold") if obj.get("hold") in ("left", "right", "none") else "none"
        hold_ms = _as_int(obj.get("hold_ms"), 500, 50, 10000)
    else:
        enabled = False
        tap = "none"
        hold = "none"
        hold_ms = 500
    return {"enabled": enabled, "tap": tap, "hold": hold, "hold_ms": hold_ms}


def _gesture_default_enabled(layout: dict, scope: str) -> bool:
    return bool(_gesture_effective_defaults(layout, scope)["enabled"])


def _set_gesture_default_field(
    layout: dict,
    scope: str,
    key: str,
    value: Any,
    changed: Optional[Callable[[], None]],
) -> None:
    gestures = _ensure_dict(layout, "gestures")
    current = _gesture_effective_defaults(layout, scope)
    obj = _ensure_dict(gestures, scope)
    # 对象存在时 config.c 默认 enabled=true；显式写入当前状态，避免修改字段意外启用。
    if "enabled" not in obj:
        obj["enabled"] = current["enabled"]
    if key == "enabled":
        obj["enabled"] = bool(value)
    elif key in ("tap", "hold"):
        if value in ("left", "right", "none"):
            obj[key] = value
        else:
            return
    elif key == "hold_ms":
        obj[key] = _as_int(value, current["hold_ms"], 50, 10000)
    else:
        return
    _notify(changed)


def _gesture_override_state(rule: dict, scope: str) -> tuple[str, Optional[dict]]:
    obj = rule.get(scope)
    if not isinstance(obj, dict):
        return "inherit", None
    return ("on" if _as_bool(obj.get("enabled"), True) else "off"), obj


def _gesture_override_effective(
    rule: dict,
    scope: str,
    defaults: dict[str, Any],
) -> dict[str, Any]:
    obj = rule.get(scope)
    if not isinstance(obj, dict):
        return dict(defaults)
    return {
        "enabled": _as_bool(obj.get("enabled"), True),
        "tap": obj.get("tap") if obj.get("tap") in ("left", "right", "none") else defaults["tap"],
        "hold": obj.get("hold") if obj.get("hold") in ("left", "right", "none") else defaults["hold"],
        "hold_ms": _as_int(obj.get("hold_ms"), defaults["hold_ms"], 50, 10000),
    }


def _set_gesture_override_mode(
    rule: dict,
    scope: str,
    mode: str,
    changed: Optional[Callable[[], None]],
    rebuild: Callable[[], None],
) -> None:
    if mode == "inherit":
        if scope in rule:
            rule.pop(scope, None)
            _notify(changed)
        rebuild()
        return
    obj = rule.get(scope)
    if not isinstance(obj, dict):
        obj = {}
        rule[scope] = obj
    obj["enabled"] = mode == "on"
    _notify(changed)
    rebuild()


def _set_gesture_override_field(
    rule: dict,
    scope: str,
    key: str,
    value: Any,
    changed: Optional[Callable[[], None]],
) -> None:
    obj = rule.get(scope)
    if not isinstance(obj, dict):
        return
    if "enabled" not in obj:
        obj["enabled"] = True
    if key in ("tap", "hold"):
        if value not in ("left", "right", "none"):
            return
        obj[key] = value
    elif key == "hold_ms":
        obj[key] = _as_int(value, 500, 50, 10000)
    elif key == "enabled":
        obj[key] = bool(value)
    else:
        return
    _notify(changed)


def settings_panel(
    layout: dict,
    changed: Optional[Callable[[], None]] = None,
) -> Gtk.Widget:
    """构建布局级设置面板（指针、触摸模式、手势、显隐与触摸屏绑定）。"""
    root = _root_box()
    root.add_css_class("layout-settings")
    if not isinstance(layout, dict):
        root.append(_label(tr('无效的布局数据。'), css_class="t2k-panels-error"))
        return root

    body = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=10)
    root.append(body)

    def rebuild() -> None:
        _clear_box(body)
        _build_settings_body(layout, changed, body, rebuild)

    rebuild()
    _connect_map_refresh(root, rebuild)
    return root


def _build_settings_body(
    layout: dict,
    changed: Optional[Callable[[], None]],
    body: Gtk.Box,
    rebuild: Callable[[], None],
) -> None:
    # 基本信息
    info_card, info_body = _section(tr('基本信息'))
    name_value = layout.get("name") if isinstance(layout.get("name"), str) else ""

    def on_name_change(text: str, entry: Gtk.Entry) -> None:
        if _utf8_len(text) > 127:
            _set_class(entry, "t2k-panels-invalid", True)
            return
        _set_class(entry, "t2k-panels-invalid", False)
        if layout.get("name") != text:
            layout["name"] = text
            _notify(changed)

    info_body.append(
        _entry_row(
            tr('布局名称'),
            name_value,
            tr('例如 我的布局'),
            on_name_change,
            subtitle=tr('最多 127 字节（UTF-8）'),
        )[0]
    )

    combo_delay = _as_int(layout.get("combo_delay_ms"), 30, 1, 1000)

    def set_combo_delay(value: float | int) -> None:
        out = _as_int(value, combo_delay, 1, 1000)
        if layout.get("combo_delay_ms") != out:
            layout["combo_delay_ms"] = out
            _notify(changed)

    info_body.append(
        _number_row(
            tr('组合键间隔（毫秒）'),
            combo_delay,
            1,
            1000,
            5,
            0,
            set_combo_delay,
            subtitle="1 .. 1000 ms",
        )
    )

    body.append(info_card)

    # 触摸模式
    mode_card, mode_body = _section(tr('触摸模式'), tr('此布局独立保存，切换布局时自动恢复'))
    current_mode = layout.get("touch_mode", "touchpad").replace("-", "_")
    first_mode = None

    def show_options(mode: str) -> None:
        touchpad_card.set_visible(mode == "touchpad" or has_pad_region)
        gesture_card.set_visible(mode != "touchscreen_blocked")
        windows_card.set_visible(mode != "touchscreen_blocked")
        hide_on_touch_row.set_visible(mode != "touchscreen_blocked")

    def select_touch_mode(button: Gtk.ToggleButton, mode: str) -> None:
        if not button.get_active():
            return
        show_options(mode)
        if layout.get("touch_mode") != mode:
            layout["touch_mode"] = mode
            _notify(changed)

    for mode, title in MODES:
        btn = Gtk.ToggleButton()
        btn.add_css_class("t2k-panels-slot")
        if first_mode is None:
            first_mode = btn
        else:
            btn.set_group(first_mode)
        btn.set_hexpand(True)
        row = Gtk.Box(spacing=6)
        content = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=2, hexpand=True)
        content.append(_label(title, css_class="t2k-panels-section-title"))
        content.append(_label(MODE_DESCRIPTIONS[mode], css_class="t2k-panels-muted"))
        row.append(content)
        mark = Gtk.Image.new_from_icon_name("object-select-symbolic")
        btn.bind_property("active", mark, "visible", GObject.BindingFlags.SYNC_CREATE)
        row.append(mark)
        btn.set_child(row)
        btn.set_active(mode == current_mode)
        btn.connect("toggled", select_touch_mode, mode)
        mode_body.append(btn)
    body.append(mode_card)

    # 振动开关（Xbox uinput 无法开启）
    pads = [c for c in _controllers(layout) if _controller_kind(c) == "pad"]
    supports_vibration = any(c.get("backend") == "usbip" for c in pads)
    if supports_vibration:
        vibration_subtitle = tr('USB/IP 手柄的游戏振动反馈（默认开启）')
        vibration_tip = None
    elif pads:
        vibration_subtitle = tr('Xbox 360 (uinput) 不支持振动，无法开启')
        vibration_tip = tr('Xbox 360 (uinput) 没有力反馈接口，无法开启振动')
    else:
        vibration_subtitle = tr('当前布局没有手柄，无法开启振动')
        vibration_tip = tr('添加 USB/IP 手柄后才能开启振动')
    vibration_enabled = supports_vibration and _as_bool(layout.get("vibration"), True)

    def set_vibration(value: bool) -> None:
        if not supports_vibration:
            return
        if layout.get("vibration") != bool(value):
            layout["vibration"] = bool(value)
            _notify(changed)

    vibration_card, vibration_body = _section(tr('振动'), tr('USB/IP 游戏手柄的振动开关'))
    vibration_body.append(
        _switch_row(
            tr('启用振动'),
            vibration_subtitle,
            vibration_enabled,
            set_vibration,
            sensitive=supports_vibration,
            tooltip=vibration_tip,
        )
    )
    body.append(vibration_card)

    # 光标与显隐
    cursor_card, cursor_body = _section(tr('光标与显隐'), tr('闲置隐藏和触摸时隐藏光标'))
    idle_ms = _as_int(layout.get("cursor_idle_hide_ms"), 3000, 0, 3600000)

    def set_idle_ms(value: float | int) -> None:
        out = _as_int(value, idle_ms, 0, 3600000)
        if layout.get("cursor_idle_hide_ms") != out:
            layout["cursor_idle_hide_ms"] = out
            _notify(changed)

    cursor_body.append(
        _number_row(
            tr('闲置后自动隐藏光标（毫秒）'),
            idle_ms,
            0,
            3600000,
            100,
            0,
            set_idle_ms,
            subtitle=tr('0 = 不自动隐藏；范围 0 .. 3600000 ms'),
            scale=False,
        )
    )
    preset_row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=4)
    preset_row.set_homogeneous(True)
    for value, label in ((0, tr('从不')), (1000, tr('1秒')), (3000, tr('3秒')), (10000, tr('10秒')), (60000, tr('60秒'))):
        def choose_preset(v: int = value) -> None:
            if layout.get("cursor_idle_hide_ms") != v:
                layout["cursor_idle_hide_ms"] = v
                _notify(changed)
            rebuild()

        preset_row.append(_chip(label, active=(idle_ms == value), on_click=choose_preset))
    cursor_body.append(preset_row)

    hide_on_touch = _as_bool(layout.get("touchscreen_hide_cursor"), True)

    def set_hide_on_touch(value: bool) -> None:
        if layout.get("touchscreen_hide_cursor") != bool(value):
            layout["touchscreen_hide_cursor"] = bool(value)
            _notify(changed)

    hide_on_touch_row = _switch_row(
        tr('触摸屏幕时隐藏光标'),
        tr('touchscreen_hide_cursor（默认开启）'),
        hide_on_touch,
        set_hide_on_touch,
    )
    cursor_body.append(hide_on_touch_row)
    body.append(cursor_card)

    # 触控板指针选项
    has_pad_region = any(
        c.get("type") == "touchpad"
        for orient in layout.get("orientations", {}).values() if isinstance(orient, dict)
        for layer in orient.get("layers", [])
        for c in layer["controls"]
    )
    touchpad_card, touchpad_body = _section(tr('触控板选项'))
    touchpad = _dict_at(layout, "touchpad")

    def set_touchpad_bool(key: str, value: bool) -> None:
        obj = _ensure_dict(layout, "touchpad")
        if obj.get(key) != bool(value):
            obj[key] = bool(value)
            _notify(changed)

    for key, title, subtitle, default in (
        ("tap_to_click", tr('轻点即点击'), tr('tap_to_click（默认开启）'), True),
        ("two_finger_right_click", tr('双指轻点右键'), tr('two_finger_right_click（默认开启）'), True),
        ("double_tap_right_click", tr('双击右键'), tr('double_tap_right_click（默认关闭）'), False),
        ("tap_drag", tr('轻点拖动'), tr('tap_drag（默认开启）'), True),
    ):
        touchpad_body.append(
            _switch_row(
                title,
                subtitle,
                _as_bool(touchpad.get(key), default),
                lambda v, k=key: set_touchpad_bool(k, v),
            )
        )

    double_tap_ms = _as_int(touchpad.get("double_tap_ms"), 250, 100, 1000)

    def set_double_tap_ms(value: float | int) -> None:
        obj = _ensure_dict(layout, "touchpad")
        out = _as_int(value, double_tap_ms, 100, 1000)
        if obj.get("double_tap_ms") != out:
            obj["double_tap_ms"] = out
            _notify(changed)

    touchpad_body.append(
        _number_row(
            tr('双击判定间隔（毫秒）'),
            double_tap_ms,
            100,
            1000,
            10,
            0,
            set_double_tap_ms,
            subtitle="100 .. 1000 ms",
        )
    )
    body.append(touchpad_card)

    # 手势默认
    gestures = _dict_at(layout, "gestures")
    gestures_enabled = _as_bool(gestures.get("enabled"), False)
    gesture_card, gesture_body = _section(tr('手势默认'), tr('此布局的总开关与 GUI / 相机默认手势'))

    def set_gestures_enabled(value: bool) -> None:
        obj = _ensure_dict(layout, "gestures")
        if obj.get("enabled") != bool(value):
            obj["enabled"] = bool(value)
            _notify(changed)

    gesture_body.append(
        _switch_row(
            tr('启用手势总开关'),
            tr('gestures.enabled（默认关闭）'),
            gestures_enabled,
            set_gestures_enabled,
        )
    )

    for scope, scope_title in (("gui", tr('GUI 默认手势')), ("camera", tr('相机默认手势'))):
        defaults = _gesture_effective_defaults(layout, scope)
        sub = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=5)
        sub.add_css_class("t2k-panels-section")
        sub.append(_label(scope_title, css_class="t2k-panels-section-title"))
        sub.append(
            _switch_row(
                tr('启用'),
                f"gestures.{scope}.enabled",
                defaults["enabled"],
                lambda v, s=scope: _set_gesture_default_field(layout, s, "enabled", v, changed),
            )
        )
        sub.append(_label(tr('轻点按钮（tap）')))
        sub.append(
            _segmented(
                GESTURE_BUTTONS,
                defaults["tap"],
                lambda v, s=scope: _set_gesture_default_field(layout, s, "tap", v, changed),
            )
        )
        sub.append(_label(tr('长按按钮（hold）')))
        sub.append(
            _segmented(
                GESTURE_BUTTONS,
                defaults["hold"],
                lambda v, s=scope: _set_gesture_default_field(layout, s, "hold", v, changed),
            )
        )
        sub.append(
            _number_row(
                tr('长按判定（毫秒）'),
                defaults["hold_ms"],
                50,
                10000,
                10,
                0,
                lambda v, s=scope: _set_gesture_default_field(layout, s, "hold_ms", v, changed),
                subtitle="50 .. 10000 ms",
            )
        )
        gesture_body.append(sub)
    body.append(gesture_card)

    # 窗口手势规则
    windows = gestures.get("windows") if isinstance(gestures.get("windows"), list) else []
    windows_card, windows_body = _section(
        tr('窗口手势规则'),
        trf('已用 {0} / 32。Touch2Key 按应用 ID 或窗口标题匹配，采用第一条符合的规则。', len(windows)),
    )

    if not gestures_enabled and windows:
        warn = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=6)
        warn.append(_label(tr('手势总开关已关闭，窗口规则暂不生效。'), css_class="t2k-panels-note", hexpand=True))
        enable_btn = _chip(
            tr('启用'),
            on_click=lambda: _enable_gestures(layout, changed, rebuild),
        )
        enable_btn.set_hexpand(False)
        warn.append(enable_btn)
        windows_body.append(warn)

    add_btn = _chip(
        tr('＋ 添加窗口规则'),
        sensitive=(len(windows) < 32),
        on_click=lambda: _add_window_rule(layout, changed, rebuild),
        tooltip=tr('最多 32 条规则') if len(windows) >= 32 else tr('新增一条窗口手势规则'),
    )
    windows_body.append(add_btn)

    if not windows:
        windows_body.append(_label(tr('尚未配置窗口规则。'), css_class="t2k-panels-muted"))
    else:
        for idx, rule in enumerate(windows):
            if not isinstance(rule, dict):
                continue
            rule_card = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=6)
            rule_card.add_css_class("t2k-panels-section")
            rule_header = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=6)
            rule_header.append(_label(trf('窗口规则 #{0}', idx + 1), css_class="t2k-panels-section-title", hexpand=True))
            delete_btn = _chip(
                tr('删除'),
                on_click=lambda i=idx: _delete_window_rule(layout, i, changed, rebuild),
                tooltip=tr('删除这条窗口规则'),
            )
            delete_btn.add_css_class("t2k-panels-danger")
            delete_btn.set_hexpand(False)
            rule_header.append(delete_btn)
            rule_card.append(rule_header)

            status_label = _label(
                tr('至少填写一项。两项都填时，应用 ID 和窗口标题都要完全匹配。'),
                css_class="t2k-panels-muted",
            )

            def on_window_field(field: str, text: str, entry: Gtk.Entry, r: dict = rule, st: Gtk.Label = status_label) -> None:
                _update_window_rule_field(r, field, text, entry, st, changed)

            app_entry_box, _ = _entry_row(
                tr('应用 ID（app_id）'),
                rule.get("app_id") if isinstance(rule.get("app_id"), str) else "",
                tr('例如 org.example.Game（可留空）'),
                lambda text, entry, r=rule, st=status_label: on_window_field("app_id", text, entry, r, st),
            )
            title_entry_box, _ = _entry_row(
                tr('窗口标题'),
                rule.get("title") if isinstance(rule.get("title"), str) else "",
                tr('输入窗口标题（可留空）'),
                lambda text, entry, r=rule, st=status_label: on_window_field("title", text, entry, r, st),
            )
            rule_card.append(app_entry_box)
            rule_card.append(title_entry_box)
            rule_card.append(status_label)

            for scope, scope_title in (("gui", tr('GUI 手势')), ("camera", tr('相机手势'))):
                defaults = _gesture_effective_defaults(layout, scope)
                mode, override = _gesture_override_state(rule, scope)
                override_box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=5)
                override_box.add_css_class("t2k-panels-section")
                override_box.append(_label(scope_title, css_class="t2k-panels-section-title"))

                mode_row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=4)
                mode_row.set_homogeneous(True)
                for value, label in (("inherit", tr('继承')), ("on", tr('启用')), ("off", tr('禁用'))):
                    mode_row.append(
                        _chip(
                            label,
                            active=(mode == value),
                            on_click=lambda v=value, r=rule, s=scope: _set_gesture_override_mode(
                                r, s, v, changed, rebuild
                            ),
                        )
                    )
                override_box.append(mode_row)

                if override is None:
                    summary = (
                        trf('继承默认：{0} / {1} / {2} ms', GESTURE_BUTTON_LABELS.get(defaults['tap'], defaults['tap']), GESTURE_BUTTON_LABELS.get(defaults['hold'], defaults['hold']), defaults['hold_ms'])
                    )
                    override_box.append(_label(summary, css_class="t2k-panels-muted"))
                else:
                    eff = _gesture_override_effective(rule, scope, defaults)
                    override_box.append(_label(tr('轻点按钮（tap）')))
                    override_box.append(
                        _segmented(
                            GESTURE_BUTTONS,
                            eff["tap"],
                            lambda v, r=rule, s=scope: _set_gesture_override_field(r, s, "tap", v, changed),
                        )
                    )
                    override_box.append(_label(tr('长按按钮（hold）')))
                    override_box.append(
                        _segmented(
                            GESTURE_BUTTONS,
                            eff["hold"],
                            lambda v, r=rule, s=scope: _set_gesture_override_field(r, s, "hold", v, changed),
                        )
                    )
                    override_box.append(
                        _number_row(
                            tr('长按判定（毫秒）'),
                            eff["hold_ms"],
                            50,
                            10000,
                            10,
                            0,
                            lambda v, r=rule, s=scope: _set_gesture_override_field(r, s, "hold_ms", v, changed),
                            subtitle="50 .. 10000 ms",
                        )
                    )
                rule_card.append(override_box)

            windows_body.append(rule_card)
    body.append(windows_card)
    show_options(current_mode)

    # 触摸屏绑定（游戏内只读；需独立编辑并重启）
    in_game = os.environ.get("T2K_EDITOR_IN_GAME") == "1"
    if in_game and os.environ.get("T2K_EDITOR_NESTED", os.environ.get("T2K_UI_SCALE")):
        return
    touchscreens = layout.get("touchscreens")
    touchscreen_list = touchscreens if isinstance(touchscreens, list) else []
    touch_card, touch_body = _section(
        tr('触摸屏绑定'),
        tr('多屏时指定每块实体触摸屏对应的显示器。单屏通常可留空。'),
    )
    if in_game:
        touch_body.append(
            _label(
                tr('请在独立编辑器修改，重启会话后生效。'),
                css_class="t2k-panels-note",
            )
        )
        if not touchscreen_list:
            touch_body.append(_label(tr('未配置触摸屏绑定。'), css_class="t2k-panels-muted"))
        else:
            for idx, item in enumerate(touchscreen_list):
                if not isinstance(item, dict):
                    continue
                entry_card = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=4)
                entry_card.add_css_class("t2k-panels-section")
                entry_card.append(
                    _label(trf('绑定 #{0}', idx + 1), css_class="t2k-panels-section-title")
                )
                dev = item.get("device") if isinstance(item.get("device"), str) else ""
                out = item.get("output") if isinstance(item.get("output"), str) else ""
                entry_card.append(_label(trf('设备：{0}', dev or tr('（空）')), css_class="t2k-panels-muted"))
                entry_card.append(_label(trf('输出：{0}', out or tr('（空）')), css_class="t2k-panels-muted"))
                touch_body.append(entry_card)
    else:
        add_touch = _chip(
            tr('＋ 添加触摸屏绑定'),
            sensitive=(len(touchscreen_list) < 16),
            on_click=lambda: _add_touchscreen_binding(layout, changed, rebuild),
            tooltip=tr('最多 16 条绑定') if len(touchscreen_list) >= 16 else tr('新增一条触摸屏绑定'),
        )
        touch_body.append(add_touch)
        if not touchscreen_list:
            touch_body.append(_label(tr('未配置触摸屏绑定。'), css_class="t2k-panels-muted"))
        else:
            for idx, item in enumerate(touchscreen_list):
                if not isinstance(item, dict):
                    continue
                entry_card = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=5)
                entry_card.add_css_class("t2k-panels-section")
                head = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=6)
                head.append(_label(trf('绑定 #{0}', idx + 1), css_class="t2k-panels-section-title", hexpand=True))
                del_btn = _chip(
                    tr('删除'),
                    on_click=lambda i=idx: _delete_touchscreen_binding(layout, i, changed, rebuild),
                )
                del_btn.add_css_class("t2k-panels-danger")
                del_btn.set_hexpand(False)
                head.append(del_btn)
                entry_card.append(head)

                status = _label(tr('device 与 output 均需非空；device 不可重复。'), css_class="t2k-panels-muted")
                dev_box, _ = _entry_row(
                    "device",
                    item.get("device") if isinstance(item.get("device"), str) else "",
                    tr('/dev/input/event5、event5、设备名或 KEY=VALUE'),
                    lambda text, entry, i=idx, st=status: _update_touchscreen_field(
                        layout, i, "device", text, entry, st, changed
                    ),
                )
                out_box, _ = _entry_row(
                    "output",
                    item.get("output") if isinstance(item.get("output"), str) else "",
                    tr('Sway 输出名，例如 DP-1'),
                    lambda text, entry, i=idx, st=status: _update_touchscreen_field(
                        layout, i, "output", text, entry, st, changed
                    ),
                )
                entry_card.append(dev_box)
                entry_card.append(out_box)
                entry_card.append(status)
                touch_body.append(entry_card)
    body.append(touch_card)


def _enable_gestures(
    layout: dict,
    changed: Optional[Callable[[], None]],
    rebuild: Callable[[], None],
) -> None:
    obj = _ensure_dict(layout, "gestures")
    if obj.get("enabled") is not True:
        obj["enabled"] = True
        _notify(changed)
    rebuild()


def _add_window_rule(
    layout: dict,
    changed: Optional[Callable[[], None]],
    rebuild: Callable[[], None],
) -> None:
    gestures = _ensure_dict(layout, "gestures")
    windows = gestures.get("windows")
    if not isinstance(windows, list):
        windows = []
        gestures["windows"] = windows
    if len(windows) >= 32:
        return
    windows.append({"title": tr('新窗口')})
    _notify(changed)
    rebuild()


def _delete_window_rule(
    layout: dict,
    index: int,
    changed: Optional[Callable[[], None]],
    rebuild: Callable[[], None],
) -> None:
    gestures = _dict_at(layout, "gestures")
    windows = gestures.get("windows")
    if not isinstance(windows, list) or not (0 <= index < len(windows)):
        return
    windows.pop(index)
    _notify(changed)
    rebuild()


def _update_window_rule_field(
    rule: dict,
    field: str,
    text: str,
    entry: Gtk.Entry,
    status: Gtk.Label,
    changed: Optional[Callable[[], None]],
) -> None:
    other_field = "title" if field == "app_id" else "app_id"
    other = rule.get(other_field)
    other_nonempty = isinstance(other, str) and bool(other)
    if _utf8_len(text) > 127:
        _set_class(entry, "t2k-panels-invalid", True)
        status.set_text(tr('字段过长：最多 127 字节（UTF-8）。'))
        status.remove_css_class("t2k-panels-muted")
        status.add_css_class("t2k-panels-error")
        return
    if not text:
        if not other_nonempty:
            _set_class(entry, "t2k-panels-invalid", True)
            status.set_text(tr('app_id 与 title 至少填写一项；当前配置未被改为无效值。'))
            status.remove_css_class("t2k-panels-muted")
            status.add_css_class("t2k-panels-error")
            return
        _set_class(entry, "t2k-panels-invalid", False)
        if field in rule:
            rule.pop(field, None)
            _notify(changed)
    else:
        _set_class(entry, "t2k-panels-invalid", False)
        if rule.get(field) != text:
            rule[field] = text
            _notify(changed)
    status.set_text(tr('app_id 与 title 至少填写一项（各最多 127 字节）。'))
    status.remove_css_class("t2k-panels-error")
    status.add_css_class("t2k-panels-muted")


def _add_touchscreen_binding(
    layout: dict,
    changed: Optional[Callable[[], None]],
    rebuild: Callable[[], None],
) -> None:
    arr = layout.get("touchscreens")
    if not isinstance(arr, list):
        arr = []
        layout["touchscreens"] = arr
    if len(arr) >= 16:
        return
    used = {item.get("device") for item in arr if isinstance(item, dict) and isinstance(item.get("device"), str)}
    n = 1
    while f"touchscreen-{n}" in used:
        n += 1
    arr.append({"device": f"touchscreen-{n}", "output": "output"})
    _notify(changed)
    rebuild()


def _delete_touchscreen_binding(
    layout: dict,
    index: int,
    changed: Optional[Callable[[], None]],
    rebuild: Callable[[], None],
) -> None:
    arr = layout.get("touchscreens")
    if not isinstance(arr, list) or not (0 <= index < len(arr)):
        return
    arr.pop(index)
    _notify(changed)
    rebuild()


def _update_touchscreen_field(
    layout: dict,
    index: int,
    field: str,
    text: str,
    entry: Gtk.Entry,
    status: Gtk.Label,
    changed: Optional[Callable[[], None]],
) -> None:
    arr = layout.get("touchscreens")
    if not isinstance(arr, list) or not (0 <= index < len(arr)) or not isinstance(arr[index], dict):
        return
    item = arr[index]
    max_bytes = 127 if field == "device" else 63
    if not text:
        _set_class(entry, "t2k-panels-invalid", True)
        status.set_text(trf('{0} 不能为空；当前配置未被改为无效值。', field))
        status.remove_css_class("t2k-panels-muted")
        status.add_css_class("t2k-panels-error")
        return
    if _utf8_len(text) > max_bytes:
        _set_class(entry, "t2k-panels-invalid", True)
        status.set_text(trf('{0} 最多 {1} 字节（UTF-8）。', field, max_bytes))
        status.remove_css_class("t2k-panels-muted")
        status.add_css_class("t2k-panels-error")
        return
    if field == "device":
        for i, other in enumerate(arr):
            if i == index or not isinstance(other, dict):
                continue
            if other.get("device") == text:
                _set_class(entry, "t2k-panels-invalid", True)
                status.set_text(trf('device 重复：{0}。', text))
                status.remove_css_class("t2k-panels-muted")
                status.add_css_class("t2k-panels-error")
                return
    _set_class(entry, "t2k-panels-invalid", False)
    if item.get(field) != text:
        item[field] = text
        _notify(changed)
    status.set_text(tr('device 与 output 均需非空；device 不可重复。'))
    status.remove_css_class("t2k-panels-error")
    status.add_css_class("t2k-panels-muted")

def refresh_translations() -> None:
    """Rebuild translated label tables after a live language switch."""
    global DEVICE_VARIANTS, DEVICE_VARIANTS_BY_KEY
    global MODE_DESCRIPTIONS, GESTURE_BUTTONS, GESTURE_BUTTON_LABELS, DIRECTION_NAMES
    global SEMANTIC_LABELS, CONTROL_TYPE_LABELS, DEVICE_KIND_LABELS
    DEVICE_VARIANTS = (
        ("keyboard", tr('键盘'), "keyboard", "uinput", False),
        ("mouse", tr('鼠标'), "mouse", "touchpad-worker", False),
    ) + PAD_VARIANTS
    DEVICE_VARIANTS_BY_KEY = {item[0]: item for item in DEVICE_VARIANTS}
    MODE_DESCRIPTIONS = {
        "touchpad": tr('滑动控制光标'),
        "touchscreen": tr('点击定位光标，相机下滑动转向'),
        "touchscreen_blocked": tr('仅响应屏幕按键，外接鼠标仍可用'),
    }
    GESTURE_BUTTONS = (
        ("none", tr('无')),
        ("left", tr('左键')),
        ("right", tr('右键')),
    )
    GESTURE_BUTTON_LABELS = {value: label for value, label in GESTURE_BUTTONS}
    DIRECTION_NAMES = (tr('上'), tr('下'), tr('左'), tr('右'))
    SEMANTIC_LABELS = {
        "exit_session": exit_title(),
        "exit": exit_title(),
        "wasd": tr('WASD 方向组'),
        "south": tr('南键 / 下'),
        "east": tr('东键 / 右'),
        "west": tr('西键 / 左'),
        "north": tr('北键 / 上'),
        "left_bumper": tr('左肩键'),
        "right_bumper": tr('右肩键'),
        "back": tr('返回'),
        "start": tr('开始'),
        "guide": tr('主页键'),
        "left_stick_click": tr('L3 左摇杆按下'),
        "right_stick_click": tr('R3 右摇杆按下'),
        "touchpad_click": tr('触控板按下'),
        "mic_mute": tr('麦克风静音'),
        "capture": "Capture",
        "left_trigger": tr('左扳机'),
        "right_trigger": tr('右扳机'),
        "left_stick": tr('左摇杆'),
        "right_stick": tr('右摇杆'),
        "dpad": tr('方向键（八向）'),
        "dpad_up": tr('方向键上'),
        "dpad_down": tr('方向键下'),
        "dpad_left": tr('方向键左'),
        "dpad_right": tr('方向键右'),
        "left_button": tr('鼠标左键'),
        "right_button": tr('鼠标右键'),
        "middle_button": tr('鼠标中键'),
        "wheel_up": tr('滚轮向上'),
        "wheel_down": tr('滚轮向下'),
        "touchpad": tr('触控板'),
    }
    CONTROL_TYPE_LABELS = {
        "button": tr('按键'),
        "joystick": tr('摇杆'),
        "dpad": tr('方向键'),
        "touchpad": tr('触控板'),
        "layer_switch_button": tr('图层切换'),
        "layer_switch": tr('图层切换'),
    }
    DEVICE_KIND_LABELS = {
        "pad": tr('手柄'),
        "keyboard": tr('键盘'),
        "mouse": tr('鼠标'),
        "unknown": tr('未知'),
    }


add_language_listener(refresh_translations)
