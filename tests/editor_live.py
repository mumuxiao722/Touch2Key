#!/usr/bin/env python3
"""Run inside a private headless labwc, with touch2key built in the current directory."""
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
from unittest.mock import patch
import uuid

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "editor"))
import editor
from gi.repository import Gio, GLib, Gtk
from quick_menu import QuickMenu, layout_folder


def settle(ms=160):
    loop = GLib.MainLoop()
    GLib.timeout_add(ms, loop.quit)
    loop.run()


def widgets(widget):
    yield widget
    child = widget.get_first_child()
    while child:
        yield from widgets(child)
        child = child.get_next_sibling()


def button(widget, label):
    return next(b for b in widgets(widget) if isinstance(b, Gtk.Button) and b.get_label() == label)


def bounds(widget, root):
    ok, box = widget.compute_bounds(root)
    assert ok
    return tuple(round(n) for n in (box.get_x(), box.get_y(), box.get_width(), box.get_height()))


def bindings(window):
    def click(label):
        item = button(window.binding_page, label)
        assert item.get_sensitive(), label
        item.emit("clicked")

    def validate():
        ok, reason = editor._write_validated(window.output_path, window.layout, window.binary_path)
        assert ok, reason

    controls = {c["id"]: c for c in window.canvas.all_controls()}
    window._select_control(controls["rmove"])
    window._show_inspector_tab("binding")
    click("左摇杆")
    assert controls["rmove"]["bind"]["semantic"] == "right_stick"
    click("交换绑定，move 改用右摇杆")
    assert controls["rmove"]["bind"]["semantic"] == "left_stick"
    assert controls["move"]["bind"]["semantic"] == "right_stick"
    validate()
    window._undo()
    assert window.selected_control["bind"]["semantic"] == "right_stick"
    def add_direction(name, device):
        menu = window.add_menu_btn.get_popover()
        item = next(b for b in widgets(menu) if isinstance(b, Gtk.Button)
                    and any(isinstance(w, Gtk.Label) and w.get_text() == name for w in widgets(b)))
        item.emit("clicked")
        choose = next(b for b in widgets(menu) if isinstance(b, Gtk.Button)
                      and any(isinstance(w, Gtk.Label) and w.get_text() == device for w in widgets(b)))
        choose.emit("clicked")

    add_direction("摇杆", "手柄")
    stick = window.selected_control
    assert stick["bind"] == {"device": "pad1", "semantic": "left_stick"}
    click("右摇杆")
    assert stick["bind"]["semantic"] == "right_stick"
    click("左摇杆")
    validate()
    window._duplicate_selected()
    assert window.selected_control["bind"]["device"] != stick["bind"]["device"]
    validate()
    window._undo()
    window._select_control(next(c for c in window.canvas.all_controls() if c["uuid"] == stick["uuid"]))
    window._delete_selected()
    assert [c["id"] for c in window.layout["controllers"]] == ["pad0"]
    add_direction("摇杆", "键盘")
    stick = window.selected_control
    assert stick["bind"]["semantic"] == "wasd"
    click("Xbox 360 (uinput)")
    click("左摇杆")
    click("保留原绑定，另用一个虚拟手柄")
    assert stick["bind"]["semantic"] == "left_stick"
    validate()
    add_direction("十字键", "键盘")
    assert window.selected_control["bind"]["semantic"] == "wasd"
    add_direction("十字键", "手柄")
    assert window.selected_control["bind"]["semantic"] == "dpad"
    validate()
    window._add_control("button")
    def corner_switch(label):
        row = next(w.get_parent() for w in widgets(window.control_page)
                   if isinstance(w, Gtk.Label) and w.get_text() == label)
        return next(x for x in widgets(row) if isinstance(x, Gtk.Switch))
    for label, bit in (("左上", 1), ("左下", 8), ("右上", 2), ("右下", 4)):
        sw = corner_switch(label)
        assert sw.get_active()
        sw.set_active(False)
        assert window.selected_control["corners"] == 15 & ~bit
        sw.set_active(True)
        assert window.selected_control["corners"] == 15
    for backend, key in (("Xbox 360 (USB/IP)", "Menu"), ("DualShock", "R1\n右肩键"),
                         ("DualSense", "PS"), ("Switch Pro", "Home"), ("Xbox 360 (uinput)", "Menu")):
        click(backend)
        click(key)
        validate()
    os.environ["T2K_USBIP_DISABLED"] = "内核不支持"
    window._build_control_inspector()
    for label in ("Xbox 360 (USB/IP)", "DualShock", "DualSense", "Switch Pro"):
        assert not button(window.binding_page, label).get_sensitive()
    os.environ.pop("T2K_USBIP_DISABLED")


def layout_actions(app):
    """Exercise the two-stage deletion protocol only on a private copy."""
    src = Path("layouts/default.json").resolve()
    exe = str(Path("touch2key").resolve())

    def load(path):
        assert editor._validate_file(str(path), exe)[0]
        return editor._load_layout_file(str(path))[0]

    with tempfile.TemporaryDirectory() as root, patch.dict(os.environ, {
            "XDG_CONFIG_HOME": root, "XDG_DATA_HOME": root, "T2K_DEFAULT_TEMPLATE": str(src),
            "T2K_CONFIRM_DELETE": "", "T2K_CONFIRM_EXIT": "0"}):
        left, right = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        with left, right:
            left.settimeout(1)

            def start(path):
                menu = QuickMenu(app, right.fileno(), path, load(path), None, load, "Touch2Key",
                                 lambda doc, name: editor._copy_layout(doc, name, exe))
                settle()
                return menu

            os.environ["T2K_SEND_KEYS"] = "1"
            for keys, request in ((["Esc"], "keys escape"), (["LCtrl", "C"], "keys combo:left_ctrl+c")):
                menu = start(src)
                button(menu, "发送键值").emit("clicked")
                if len(keys) > 1:
                    button(menu, "组合键").emit("clicked")
                for key in keys:
                    button(menu, key).emit("clicked")
                if len(keys) > 1:
                    button(menu, "发送组合键").emit("clicked")
                assert left.recv(4096).decode() == request
                menu.destroy()
            menu = start(src)
            menu.layouts()
            button(menu, "复制").emit("clicked")
            next(w for w in widgets(menu) if isinstance(w, Gtk.Entry)).set_text("跳跃 / 飞行")
            button(menu, "保存副本").emit("clicked")
            copy, = layout_folder().glob("*.json")
            assert uuid.UUID(copy.stem).version == 4 and load(copy)["name"] == "跳跃 / 飞行"
            menu.destroy()
            menu = start(copy)
            menu.layouts()
            button(menu, "删除").emit("clicked")
            button(menu, "Xbox 360 (uinput)").emit("clicked")
            assert left.recv(4096).decode() == "replace " + str(src)
            assert copy.exists()
            menu.destroy()
            os.environ["T2K_CONFIRM_DELETE"] = str(copy)
            menu = start(src)
            assert copy.exists()
            button(menu, "确认移到回收站").emit("clicked")
            assert not copy.exists()
            menu.destroy()

            # No repair prompt or extra copy needed for menu-free layouts.
            old = editor._copy_layout(load(src), "无菜单布局", exe)
            menu = start(src)
            menu.choose(old)
            assert left.recv(4096).decode() == "layout " + str(old)
            menu.destroy()
    print("PASS layout actions")


def menu_and_preview(w, output):
    assert not any(c.get("action") == "open_menu" for c in w.canvas.all_controls())
    assert w._make_new_control("menu") is None
    for key, other in (("swipe", "draggable"), ("draggable", "swipe")):
        options = editor._action_options({"type": "layer_switch_button", key: True})
        assert options[key] == (True, True) and options[other] == (False, False)
    canvas = w.canvas
    canvas.set_grid(False, True, 20, False)
    assert canvas._snap_move(93, 64, 50, 50, 1000, 500, 500, None)[:2] == (100, 75)
    assert canvas._snap_resize(0, 0, 93, 64, 1000, 500, 500, None, "se")[2:4] == (100, 75)
    canvas.set_grid(True, False, 10, False)
    assert canvas._snap_move(93, 64, 50, 50, 1000, 500, 500, None)[:2] == (93, 64)
    canvas.set_grid(True, True, 20, True)
    assert not any(t[0] == "menu" for t in editor.CONTROL_TYPES)
    w._select_control(next(c for c in w.canvas.all_controls() if c["id"] == "a"))
    assert all(not isinstance(item, Gtk.Label) or "快捷菜单" not in item.get_text()
               for item in widgets(w.binding_page))
    def check_opacity(expected):
        for panel in (w.inspector_panel, w.layers_panel):
            assert abs(panel.get_opacity() - expected) < .01
    from gi.repository import Gdk
    from unittest.mock import Mock
    scale = w._geom_widgets["x"]
    event = Mock()
    event.get_event_type.return_value = Gdk.EventType.BUTTON_PRESS
    assert not w._geometry_event(None, event, scale)
    check_opacity(.30)
    w._finish_geometry_preview(scale)
    check_opacity(1)
    w.preview_btn.set_active(True)
    w._geometry_event(None, event, scale)
    event.get_event_type.return_value = Gdk.EventType.BUTTON_RELEASE
    w._geometry_event(None, event, scale)
    check_opacity(.30)
    w.preview_btn.set_active(False)
    check_opacity(1)
    switches = w._option_switches
    switches["toggle"].set_active(True)
    assert not w._repeat_spin.get_sensitive() and switches["swipe"].get_sensitive()
    switches["toggle"].set_active(False)
    assert w._repeat_spin.get_sensitive()
    assert not output.exists()
    before = w._snapshot()
    w._show_inspector_tab("settings")
    restore = w.settings_page.get_first_child()
    button(restore.get_popover(), "WASD · 相机与 GUI").emit("clicked")
    assert w.layout["name"] == "WASD · 相机与 GUI" and not output.exists()
    stick = next(c for c in w.canvas.all_controls() if c["id"] == "move")
    w._select_control(stick)
    assert w.selection_scene.get_label() == "仅相机"
    button(w.control_page, "始终").emit("clicked")
    assert stick["visible_when"] == "always" and not w.selection_scene.get_visible()
    w._undo()
    w._undo()
    assert w._snapshot() == before
    print("PASS session menu, panel preview, template reset and WASD visibility")


def settings_modes(w, output):
    w._show_inspector_tab("settings")
    settle()
    scroll = w.inspector_stack.get_visible_child()
    assert not scroll.get_hscrollbar().get_mapped()
    assert bounds(w.tab_settings_btn, w)[0] >= 0
    assert w.tab_settings_btn.get_child().get_layout().is_ellipsized() is False
    modes = [b for b in widgets(w.settings_page)
             if isinstance(b, Gtk.ToggleButton) and b.has_css_class("t2k-panels-slot")]
    assert len(modes) == 3
    for index in (1, 2, 0):
        modes[index].emit("clicked")
        settle(50)
        assert [b.get_active() for b in modes] == [i == index for i in range(3)]
        expected = editor.MODES[index][0]
        assert w.layout["touch_mode"] == expected
        for text, visible in (("触控板选项", index == 0), ("窗口手势规则", index != 2)):
            label = next(l for l in widgets(w.settings_page)
                         if isinstance(l, Gtk.Label) and l.get_text() == text)
            assert label.get_mapped() == visible
        assert w._save()
        assert editor._load_layout_file(output)[0]["touch_mode"] == expected
    w._show_inspector_tab("control")


def check(app, size, scale):
    native = tuple(map(int, size.split("x")))
    subprocess.run(["wlr-randr", "--output", "HEADLESS-1", "--custom-mode", size], check=True)
    os.environ["T2K_UI_SCALE"] = str(scale)
    path = str(Path("layouts/xbox-uinput.json").resolve())
    os.environ["T2K_DEFAULT_TEMPLATE"] = path
    cfg, _ = editor._load_layout_file(path)
    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as fd:
        menu = QuickMenu(app, fd.fileno(), path, cfg, None, None, "Touch2Key Editor")
        settle(350)
        assert abs(bounds(menu.panel, menu)[2] - 392 * scale) <= 1
        menu.destroy()
    with tempfile.TemporaryDirectory() as tmp:
        output = Path(tmp) / "test.json"
        w = editor.EditorWindow(app, cfg, path, str(output), "./touch2key", in_game=True)
        settle(400)
        assert w.canvas._compute_stage()[2:] == native
        assert bounds(w.canvas, w) == (0, 0, *native)
        assert bounds(w.topbar, w)[0] >= 0
        settings_modes(w, output)
        output.unlink()
        w._set_panels_visible(False)
        settle()
        c = next(c for c in w.canvas.all_controls() if c["id"] == "a")
        x, y, width, height = w.canvas._control_px(c)
        center = x + width / 2, y + height / 2
        assert w.pick(*center, Gtk.PickFlags.DEFAULT) == w.canvas
        w.canvas._click_pressed(None, 1, *center)
        settle()
        assert w.selected_control is c and bounds(w.selection_bar, w)[1] > y + height
        n = len(w.canvas.all_controls())
        button(w.selection_bar, "复制").emit("clicked")
        assert len(w.canvas.all_controls()) == n + 1
        button(w.selection_bar, "删除").emit("clicked")
        assert len(w.canvas.all_controls()) == n
        if size == "3048x2032":
            menu_and_preview(w, output)
            bindings(w)
        w._add_control("button")
        w.selected_control.pop("auto_label", None)
        w.selected_control["label"] = "跳跃"
        assert w._save() and w.get_mapped()
        w.selected_control["label"] = "不写入"
        assert "跳跃" in output.read_text() and "不写入" not in output.read_text()
        assert w.exit_code == 0
        w.exit_widget.popup()
        settle(60)
        button(w.exit_popover, "直接退出").emit("clicked")
        assert not w._exiting and button(w.exit_popover, "确认直接退出").get_visible()
        button(w.exit_popover, "继续编辑").emit("clicked")
        assert not w._exiting
        w.destroy()
        settle()
    print("PASS", size, scale)


if __name__ == "__main__":
    if os.getenv("WLR_BACKENDS") != "headless" or "HEADLESS-1" not in subprocess.check_output(
            ["wlr-randr"], text=True):
        sys.exit("Run in an isolated headless labwc session")
    os.environ.pop("T2K_USBIP_DISABLED", None)
    app = Gtk.Application(application_id="io.touch2key.Editor", flags=Gio.ApplicationFlags.NON_UNIQUE)
    app.register(None)
    editor._install_css(Gtk.Box().get_display())
    layout_actions(app)
    for size, scale in (("3048x2032", 2), ("1920x1080", 1.5), ("1280x720", 1),
                        ("1701x1103", 1.25), ("1280x800", 2)):
        check(app, size, scale)
