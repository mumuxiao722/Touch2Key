"""Cairo/Pango canvas for the touch2key layout editor."""
from __future__ import annotations

import math

import cairo
import gi

gi.require_version("Gtk", "4.0")
gi.require_version("Pango", "1.0")
gi.require_version("PangoCairo", "1.0")
from gi.repository import Gtk, Pango, PangoCairo

try:
    from .i18n import tr, trf, add_language_listener
except ImportError:
    from i18n import tr, trf, add_language_listener


TYPE_LABELS = {}


def refresh_translations() -> None:
    TYPE_LABELS.clear()
    TYPE_LABELS.update({
        "button": tr('按键'),
        "joystick": tr('摇杆'),
        "dpad": tr('方向键'),
        "touchpad": tr('触控板'),
        "layer_switch_button": tr('图层切换'),
        "layer_switch": tr('图层切换'),
    })


refresh_translations()
add_language_listener(refresh_translations)

TYPE_COLORS = {
    "button": (0.24, 0.66, 1.00),
    "joystick": (1.00, 0.68, 0.26),
    "dpad": (0.68, 0.49, 1.00),
    "touchpad": (0.20, 0.84, 0.74),
    "layer_switch_button": (1.00, 0.55, 0.30),
    "layer_switch": (1.00, 0.55, 0.30),
}


def _rounded_path(cr, x, y, w, h, radii):
    """Add a rounded rectangle path with independent corner radii."""
    tl, tr, br, bl = radii
    limit = max(0.0, min(w, h) * 0.5)
    tl = max(0.0, min(tl, limit))
    tr = max(0.0, min(tr, limit))
    br = max(0.0, min(br, limit))
    bl = max(0.0, min(bl, limit))
    cr.new_sub_path()
    cr.move_to(x + tl, y)
    cr.line_to(x + w - tr, y)
    if tr > 0.01:
        cr.arc(x + w - tr, y + tr, tr, -math.pi / 2.0, 0.0)
    cr.line_to(x + w, y + h - br)
    if br > 0.01:
        cr.arc(x + w - br, y + h - br, br, 0.0, math.pi / 2.0)
    cr.line_to(x + bl, y + h)
    if bl > 0.01:
        cr.arc(x + bl, y + h - bl, bl, math.pi / 2.0, math.pi)
    cr.line_to(x, y + tl)
    if tl > 0.01:
        cr.arc(x + tl, y + tl, tl, math.pi, math.pi * 1.5)
    cr.close_path()


def _corner_radii(control, w, h):
    radius = min(h * 0.22, w * 0.35, h * 0.35)
    if "corners" not in control:
        bits = 15  # Legacy appearance: all four corners rounded.
    else:
        try:
            bits = int(control.get("corners", 15)) & 15
        except (TypeError, ValueError):
            bits = 15
    return (
        radius if bits & 1 else 0.0,
        radius if bits & 2 else 0.0,
        radius if bits & 4 else 0.0,
        radius if bits & 8 else 0.0,
    )


def _float(value, default):
    try:
        result = float(value)
        return result if math.isfinite(result) else default
    except (TypeError, ValueError):
        return default


def _rect_values(control):
    rect = control.get("rect")
    if not isinstance(rect, dict):
        return 0.1, 0.1, 0.12, 0.12
    return (
        _float(rect.get("x"), 0.1),
        _float(rect.get("y"), 0.1),
        max(0.01, _float(rect.get("w"), 0.12)),
        max(0.01, _float(rect.get("h"), 0.12)),
    )


class EditorCanvas(Gtk.DrawingArea):
    """Interactive screen preview supporting drag, resize, snap and selection."""

    HANDLE_HIT = 14.0
    MIN_SIZE_PX = 20.0

    def __init__(
        self,
        layout,
        orientation_name,
        layer_index=0,
        in_game=False,
        on_select=None,
        on_begin_edit=None,
        on_end_edit=None,
        on_live_change=None,
        on_commit_change=None,
        on_notice=None,
    ):
        super().__init__()
        self.layout = layout
        self.orientation_name = orientation_name
        self.layer_index = layer_index
        self.in_game = bool(in_game)
        self._on_select = on_select
        self._on_begin_edit = on_begin_edit
        self._on_end_edit = on_end_edit
        self._on_live_change = on_live_change
        self._on_commit_change = on_commit_change
        self._on_notice = on_notice

        self.selected_id = None
        self.preview = False
        self.preview_scene = "gui"
        self.backgrounds = {}
        self.snap_enabled = True
        self.grid_visible = True
        self.grid_snap = True
        self.grid_divisions = 20
        self._stage = (0.0, 0.0, 1.0, 1.0)
        self._drag = None
        self._guides = []
        self._hover_mode = None
        self._cache_surface = None
        self._cache_valid = False

        self.set_hexpand(True)
        self.set_vexpand(True)
        self.set_focusable(True)
        self.set_can_target(True)
        self.set_draw_func(self._draw, None)

        self._drag_gesture = Gtk.GestureDrag.new()
        self._drag_gesture.set_button(1)
        self._drag_gesture.connect("drag-begin", self._drag_begin)
        self._drag_gesture.connect("drag-update", self._drag_update)
        self._drag_gesture.connect("drag-end", self._drag_end)
        self._drag_gesture.connect("cancel", self._drag_cancel)
        self.add_controller(self._drag_gesture)

        # A grouped click gesture lets a plain tap select a control while the
        # drag gesture takes over as soon as the pointer moves past threshold.
        self._click_gesture = Gtk.GestureClick.new()
        self._click_gesture.set_button(1)
        self._click_gesture.connect("pressed", self._click_pressed)
        self._click_gesture.connect("released", self._click_released)
        self.add_controller(self._click_gesture)
        try:
            self._drag_gesture.group(self._click_gesture)
        except Exception:
            try:
                self._click_gesture.group(self._drag_gesture)
            except Exception:
                pass
        self._pending_hit = None

        self._motion = Gtk.EventControllerMotion.new()
        self._motion.connect("motion", self._on_motion)
        self._motion.connect("leave", self._on_leave)
        self.add_controller(self._motion)

    # ------------------------------------------------------------------ context
    def invalidate_cache(self):
        self._cache_valid = False

    def set_context(self, layout, orientation_name, layer_index, selected_id=None):
        self.layout = layout
        self.orientation_name = orientation_name
        self.layer_index = max(0, int(layer_index))
        self.selected_id = selected_id
        self._drag = None
        self._guides = []
        self.invalidate_cache()
        self.queue_draw()

    def set_selection(self, control_id, notify=False):
        if self.selected_id == control_id:
            return
        self.selected_id = control_id
        self.invalidate_cache()
        self.queue_draw()
        if notify and self._on_select:
            self._on_select(self.get_selected_control())

    def set_preview(self, enabled):
        self.preview = bool(enabled)
        self._drag = None
        self._guides = []
        self.invalidate_cache()
        self.queue_draw()

    def set_grid(self, visible, snap, divisions, align):
        self.grid_visible = bool(visible)
        self.grid_snap = bool(snap)
        self.grid_divisions = min(100, max(4, int(divisions)))
        self.snap_enabled = bool(align)
        self._guides = []
        self.invalidate_cache()
        self.queue_draw()

    def _grid_point(self, value, extent):
        if not self.grid_snap or extent <= 0:
            return value
        return round(value / extent * self.grid_divisions) * extent / self.grid_divisions

    def refresh(self):
        self.invalidate_cache()
        self.queue_draw()

    def get_orientation(self):
        orientations = self.layout.get("orientations", {})
        orient = orientations.get(self.orientation_name) if isinstance(orientations, dict) else None
        return orient if isinstance(orient, dict) else {}

    def get_layers(self):
        layers = self.get_orientation().get("layers", [])
        return layers if isinstance(layers, list) else []

    def get_layer(self):
        layers = self.get_layers()
        if not layers:
            return {}
        self.layer_index = max(0, min(self.layer_index, len(layers) - 1))
        layer = layers[self.layer_index]
        return layer if isinstance(layer, dict) else {}

    def get_controls(self):
        controls = self.get_layer().get("controls", [])
        return controls if isinstance(controls, list) else []

    def all_controls(self):
        return [c for layer in self.get_layers() for c in layer.get("controls", [])]

    def _edit_order(self):
        # Draw and pick in the same order. List selection brings even a fully
        # overlapping control to the front, without changing runtime order.
        controls = self.all_controls()
        selected = self.get_selected_control()
        if selected is not None:
            controls = [c for c in controls if c is not selected] + [selected]
        return controls

    def get_selected_control(self):
        if self.selected_id is None:
            return None
        for control in self.get_controls():
            if isinstance(control, dict) and control.get("id") == self.selected_id:
                return control
        return None

    # --------------------------------------------------------------- coordinates
    def _compute_stage(self):
        width = max(1, self.get_width())
        height = max(1, self.get_height())
        landscape = self.orientation_name != "portrait"
        aspect = 16.0 / 9.0 if landscape else 9.0 / 16.0
        image = self.backgrounds.get(self.orientation_name)
        if image is not None:
            aspect = image.get_width() / image.get_height()
        matches_screen = (width >= height) if landscape else (height > width)
        if self.in_game and matches_screen:
            return (0.0, 0.0, float(width), float(height))
        pad = 22.0 if not self.in_game else 20.0
        avail_w = max(1.0, width - pad * 2.0)
        avail_h = max(1.0, height - pad * 2.0)
        if avail_w / avail_h > aspect:
            sh = avail_h
            sw = sh * aspect
        else:
            sw = avail_w
            sh = sw / aspect
        return ((width - sw) * 0.5, (height - sh) * 0.5, sw, sh)

    def rotate_button(self, control, clockwise):
        # Store the final screen-aligned hit rectangle so drag, resize and
        # runtime hit testing all continue to use the same coordinate system.
        _, _, sw, sh = self._compute_stage()
        short = min(sw, sh)
        rect = control["rect"]
        delta = (rect["w"] - rect["h"]) * short / 2
        rect["w"], rect["h"] = rect["h"], rect["w"]
        xmax, ymax = self.position_limits(rect)
        rect["x"] = round(max(0, min(xmax, rect["x"] + delta / sw)), 8)
        rect["y"] = round(max(0, min(ymax, rect["y"] - delta / sh)), 8)
        steps = 1 if clockwise else 3
        angle = (control.get("text_rotation", 0) + 90 * steps) % 360
        if angle:
            control["text_rotation"] = angle
        else:
            control.pop("text_rotation", None)
        if "corners" in control:
            mask = control["corners"]
            control["corners"] = ((mask << steps) | (mask >> (4 - steps))) & 15
        self.refresh()

    def position_limits(self, rect):
        _, _, sw, sh = self._compute_stage()
        short = min(sw, sh)
        return (max(0, 1 - rect["w"] * short / sw),
                max(0, 1 - rect["h"] * short / sh))

    def _preview_controls(self):
        # Render the same active layers and scene in the same order as state.c.
        layer = self.get_layer()
        trigger = layer.get("visible_when", "always")
        active = trigger if trigger.startswith("layer_active:") else "layer_active:" + layer.get("id", "")
        for candidate in self.get_layers():
            if candidate.get("visible_when", "always") not in ("always", active, self.preview_scene):
                continue
            for control in candidate.get("controls", []):
                if control.get("visible_when", "always") in ("always", self.preview_scene):
                    yield control

    def _control_px(self, control, stage=None):
        sx, sy, sw, sh = stage or self._stage
        short = min(sw, sh)
        rx, ry, rw, rh = _rect_values(control)
        return (sx + rx * sw, sy + ry * sh, rw * short, rh * short)

    def _hit_test(self, x, y):
        stage = self._compute_stage()
        selected = self.get_selected_control()
        if selected is not None and not self.preview:
            cx, cy, cw, ch = self._control_px(selected, stage)
            handles = self._handle_points(cx, cy, cw, ch)
            best = None
            best_dist = self.HANDLE_HIT
            for mode, hx, hy in handles:
                dist = math.hypot(x - hx, y - hy)
                if dist <= best_dist:
                    best_dist = dist
                    best = mode
            if best:
                return ("resize", best, selected)
        candidates = list(self._preview_controls()) if self.preview else self._edit_order()
        for control in reversed(candidates):
            if not isinstance(control, dict):
                continue
            cx, cy, cw, ch = self._control_px(control, stage)
            if cx <= x <= cx + cw and cy <= y <= cy + ch:
                return ("move", None, control)
        return (None, None, None)

    @staticmethod
    def _handle_points(x, y, w, h):
        return [
            ("nw", x, y),
            ("n", x + w * 0.5, y),
            ("ne", x + w, y),
            ("e", x + w, y + h * 0.5),
            ("se", x + w, y + h),
            ("s", x + w * 0.5, y + h),
            ("sw", x, y + h),
            ("w", x, y + h * 0.5),
        ]

    # ------------------------------------------------------------------- gestures
    def _on_motion(self, _controller, x, y):
        if self._drag is not None:
            return
        mode = "default"
        if not self.preview:
            kind, sub, _control = self._hit_test(x, y)
            if kind == "resize":
                mode = {
                    "n": "ns-resize", "s": "ns-resize",
                    "e": "ew-resize", "w": "ew-resize",
                    "nw": "nwse-resize", "se": "nwse-resize",
                    "ne": "nesw-resize", "sw": "nesw-resize",
                }.get(sub, "default")
            elif kind == "move":
                mode = "grab"
        if mode != self._hover_mode:
            self._hover_mode = mode
            try:
                self.set_cursor_from_name(mode)
            except Exception:
                pass

    def _on_leave(self, _controller):
        self._hover_mode = None
        try:
            self.set_cursor_from_name("default")
        except Exception:
            pass

    def _click_pressed(self, _gesture, _n_press, x, y):
        self.grab_focus()
        hit = self._hit_test(x, y)
        self._pending_hit = hit
        kind, _sub, control = hit
        if control is None:
            if self.selected_id is not None:
                self.selected_id = None
                self.invalidate_cache()
                self.queue_draw()
                if self._on_select:
                    self._on_select(None)
            return
        cid = control.get("id")
        if control is not self.get_selected_control():
            self.selected_id = cid
            self.invalidate_cache()
            self.queue_draw()
            if self._on_select:
                self._on_select(control)

    def _click_released(self, _gesture, _n_press, _x, _y):
        self._pending_hit = None

    def _drag_begin(self, _gesture, start_x, start_y):
        self.grab_focus()
        kind, sub, control = self._pending_hit or self._hit_test(start_x, start_y)
        self._pending_hit = None
        if control is None:
            if self.selected_id is not None:
                self.selected_id = None
                self.invalidate_cache()
                self.queue_draw()
                if self._on_select:
                    self._on_select(None)
            self._drag = None
            return
        cid = control.get("id")
        if control is not self.get_selected_control():
            self.selected_id = cid
            self.invalidate_cache()
            self.queue_draw()
            if self._on_select:
                self._on_select(control)
        if self.preview:
            self._drag = None
            return
        self.grab_focus()
        stage = self._compute_stage()
        self._stage = stage
        rect = _rect_values(control)
        key = "drag:%s" % cid
        if self._on_begin_edit:
            self._on_begin_edit(key)
        self._drag = {
            "control": control,
            "id": cid,
            "kind": kind,
            "handle": sub,
            "origin": rect,
            "stage": stage,
            "changed": False,
            "key": key,
        }

    def _drag_update(self, _gesture, offset_x, offset_y):
        state = self._drag
        if state is None or self.preview:
            return
        stage = state["stage"]
        sx, sy, sw, sh = stage
        short = min(sw, sh)
        if short <= 1.0:
            return
        ox, oy, ow, oh = state["origin"]
        rx = ox * sw
        ry = oy * sh
        rw = ow * short
        rh = oh * short
        guides = []

        if state["kind"] == "move":
            nx = rx + offset_x
            ny = ry + offset_y
            if self.snap_enabled or self.grid_snap:
                nx, ny, guides = self._snap_move(nx, ny, rw, rh, sw, sh, short, state["control"])
            nx = max(0.0, min(nx, sw - rw))
            ny = max(0.0, min(ny, sh - rh))
            left, top, right, bottom = nx, ny, nx + rw, ny + rh
        else:
            left, top, right, bottom = rx, ry, rx + rw, ry + rh
            handle = state["handle"] or ""
            if "w" in handle:
                left = rx + offset_x
            if "e" in handle:
                right = rx + rw + offset_x
            if "n" in handle:
                top = ry + offset_y
            if "s" in handle:
                bottom = ry + rh + offset_y
            if self.snap_enabled or self.grid_snap:
                left, top, right, bottom, guides = self._snap_resize(
                    left, top, right, bottom, sw, sh, short, state["control"], handle
                )
            # Constrain only the moving edges, including on small canvases.
            minimum = min(max(self.MIN_SIZE_PX, short * 0.03), short)
            maximum = short * 1.5
            if "w" in handle:
                left = max(0, right - maximum, min(left, right - minimum))
            if "e" in handle:
                right = min(sw, left + maximum, max(right, left + minimum))
            if "n" in handle:
                top = max(0, bottom - maximum, min(top, bottom - minimum))
            if "s" in handle:
                bottom = min(sh, top + maximum, max(bottom, top + minimum))

        nx = max(0.0, min(0.999999, left / sw))
        ny = max(0.0, min(0.999999, top / sh))
        nw = max(0.01, min(1.5, (right - left) / short))
        nh = max(0.01, min(1.5, (bottom - top) / short))
        values = (round(nx, 6), round(ny, 6), round(nw, 6), round(nh, 6))
        old_values = _rect_values(state["control"])
        if values == tuple(round(v, 6) for v in old_values):
            return
        rect = state["control"].setdefault("rect", {})
        rect["x"], rect["y"], rect["w"], rect["h"] = values
        state["changed"] = True
        self._guides = guides
        self.queue_draw()
        if self._on_live_change:
            self._on_live_change(state["control"])

    def _snap_candidates(self, sw, sh, short, moving):
        if not self.snap_enabled:
            return [], []
        x_candidates = [0.0, sw * 0.5, sw]
        y_candidates = [0.0, sh * 0.5, sh]
        for control in self.all_controls():
            if control is moving or not isinstance(control, dict):
                continue
            ox, oy, ow, oh = _rect_values(control)
            px = ox * sw
            py = oy * sh
            pw = ow * short
            ph = oh * short
            x_candidates.extend([px, px + pw * 0.5, px + pw])
            y_candidates.extend([py, py + ph * 0.5, py + ph])
        return x_candidates, y_candidates

    def _snap_move(self, x, y, w, h, sw, sh, short, moving):
        guides = []
        x_candidates, y_candidates = self._snap_candidates(sw, sh, short, moving)
        best_dx = None
        for cand in x_candidates:
            for point in (x, x + w * 0.5, x + w):
                delta = cand - point
                if abs(delta) <= 8.0 and (best_dx is None or abs(delta) < abs(best_dx[0])):
                    best_dx = (delta, cand)
        if best_dx is not None:
            x += best_dx[0]
            guides.append(("v", best_dx[1]))
        else:
            x = self._grid_point(x, sw)
        best_dy = None
        for cand in y_candidates:
            for point in (y, y + h * 0.5, y + h):
                delta = cand - point
                if abs(delta) <= 8.0 and (best_dy is None or abs(delta) < abs(best_dy[0])):
                    best_dy = (delta, cand)
        if best_dy is not None:
            y += best_dy[0]
            guides.append(("h", best_dy[1]))
        else:
            y = self._grid_point(y, sh)
        return x, y, guides

    def _snap_resize(self, left, top, right, bottom, sw, sh, short, moving, handle):
        guides = []
        x_candidates, y_candidates = self._snap_candidates(sw, sh, short, moving)
        def snap_edge(value, candidates, axis, extent):
            nearest = min(candidates, key=lambda point: abs(point - value), default=None)
            if nearest is not None and abs(value - nearest) <= 8:
                guides.append((axis, nearest))
                return nearest
            return self._grid_point(value, extent)

        if "w" in handle:
            left = snap_edge(left, x_candidates, "v", sw)
        if "e" in handle:
            right = snap_edge(right, x_candidates, "v", sw)
        if "n" in handle:
            top = snap_edge(top, y_candidates, "h", sh)
        if "s" in handle:
            bottom = snap_edge(bottom, y_candidates, "h", sh)
        return left, top, right, bottom, guides

    def _drag_end(self, _gesture, _offset_x, _offset_y):
        state = self._drag
        self._drag = None
        self._guides = []
        if state is None:
            return
        if self._on_end_edit:
            self._on_end_edit()
        if state.get("changed") and self._on_commit_change:
            self._on_commit_change(state["control"])
        self.queue_draw()

    def _drag_cancel(self, _gesture, _sequence):
        state = self._drag
        if state is None:
            return
        control = state["control"]
        rect = control.setdefault("rect", {})
        ox, oy, ow, oh = state["origin"]
        rect["x"], rect["y"], rect["w"], rect["h"] = ox, oy, ow, oh
        self._drag = None
        self._guides = []
        if self._on_end_edit:
            self._on_end_edit()
        self.queue_draw()

    def nudge_selected(self, dx, dy):
        control = self.get_selected_control()
        if control is None or self.preview:
            return False
        if self._on_begin_edit:
            self._on_begin_edit("nudge:%s" % control.get("id"))
        rect = control.setdefault("rect", {})
        x, y, w, h = _rect_values(control)
        xmax, ymax = self.position_limits({"w": w, "h": h})
        nx = max(0.0, min(xmax, x + dx))
        ny = max(0.0, min(ymax, y + dy))
        rect["x"], rect["y"], rect["w"], rect["h"] = (
            round(nx, 6), round(ny, 6), round(w, 6), round(h, 6)
        )
        self.queue_draw()
        if self._on_live_change:
            self._on_live_change(control)
        if self._on_end_edit:
            self._on_end_edit()
        if self._on_commit_change:
            self._on_commit_change(control)
        return True

    # -------------------------------------------------------------------- drawing
    def _draw_base(self, cr, width, height, stage, selected):
        if not self.in_game:
            grad = cairo.LinearGradient(0, 0, width, height)
            grad.add_color_stop_rgb(0.0, 0.030, 0.046, 0.072)
            grad.add_color_stop_rgb(0.55, 0.023, 0.034, 0.054)
            grad.add_color_stop_rgb(1.0, 0.017, 0.025, 0.041)
            cr.set_source(grad)
            cr.paint()

        sx, sy, sw, sh = stage
        self._draw_stage(cr, sx, sy, sw, sh)

        if self.preview:
            for control in self._preview_controls():
                self._draw_control(cr, control, stage)
            return

        controls = self._edit_order()
        for control in controls:
            if control is selected:
                continue
            self._draw_control(cr, control, stage)
        self._draw_stage_chrome(cr, stage, len(controls))

    def _draw(self, _area, cr, width, height, _user_data=None):
        stage = self._compute_stage()
        self._stage = stage
        selected = None if self.preview else self.get_selected_control()

        # Cache every control except the selected one. While dragging, only
        # the selected control moves, so the rest of the fullscreen canvas can
        # be blitted instead of redoing Pango/Cairo for all controls per frame.
        # GTK may hand us a cairo.RecordingSurface (which has no pixel size),
        # so derive the backing size from the widget allocation and scale.
        try:
            scale = max(1, int(self.get_scale_factor()))
        except Exception:
            scale = 1
        cw = max(1, int(round(max(1.0, float(width)) * scale)))
        ch = max(1, int(round(max(1.0, float(height)) * scale)))
        if (self._cache_surface is None or
                self._cache_surface.get_width() != cw or
                self._cache_surface.get_height() != ch):
            self._cache_surface = cairo.ImageSurface(cairo.FORMAT_ARGB32, cw, ch)
            self._cache_valid = False
        if not self._cache_valid:
            mcx = cairo.Context(self._cache_surface)
            mcx.set_operator(cairo.OPERATOR_CLEAR)
            mcx.paint()
            mcx.set_operator(cairo.OPERATOR_OVER)
            mcx.save()
            mcx.scale(cw / max(1.0, float(width)), ch / max(1.0, float(height)))
            self._draw_base(mcx, width, height, stage, selected)
            mcx.restore()
            self._cache_surface.flush()
            self._cache_valid = True

        cr.save()
        cr.scale(max(1.0, float(width)) / cw, max(1.0, float(height)) / ch)
        cr.set_source_surface(self._cache_surface, 0, 0)
        cr.get_source().set_filter(cairo.FILTER_NEAREST)
        cr.paint()
        cr.restore()

        if self.preview:
            return
        if selected is not None:
            self._draw_control(cr, selected, stage, selected=True)
        self._draw_guides(cr, stage)

    def _draw_stage(self, cr, sx, sy, sw, sh):
        if not self.in_game:
            for spread, alpha in ((18, 0.14), (10, 0.17), (4, 0.20)):
                cr.save()
                cr.set_source_rgba(0.0, 0.0, 0.0, alpha)
                _rounded_path(cr, sx - spread * 0.25, sy - spread * 0.15,
                              sw + spread * 0.5, sh + spread * 0.5, [26, 26, 26, 26])
                cr.fill()
                cr.restore()
        cr.save()
        if self.in_game:
            fill_a = 0.045 if self.preview else 0.095
            cr.set_source_rgba(0.015, 0.030, 0.052, fill_a)
        else:
            cr.set_source_rgba(0.040, 0.065, 0.098, 1.0)
        _rounded_path(cr, sx, sy, sw, sh, [22, 22, 22, 22])
        cr.fill_preserve()
        cr.set_line_width(1.4)
        cr.set_source_rgba(0.40, 0.66, 0.94, 0.20 if self.preview else 0.34)
        cr.stroke()
        cr.restore()
        image = self.backgrounds.get(self.orientation_name)
        if image is not None and not self.in_game:
            cr.save()
            cr.translate(sx, sy)
            cr.scale(sw / image.get_width(), sh / image.get_height())
            cr.set_source_surface(image, 0, 0)
            cr.paint()
            cr.restore()

        if not self.preview and self.grid_visible:
            cr.save()
            _rounded_path(cr, sx, sy, sw, sh, [22, 22, 22, 22])
            cr.clip()
            cr.set_line_width(1.0)
            for i in range(1, self.grid_divisions):
                x = sx + sw * i / self.grid_divisions
                y = sy + sh * i / self.grid_divisions
                alpha = .38 if i * 2 == self.grid_divisions else (.24 if i % 5 == 0 else .14)
                cr.set_source_rgba(.65, .82, 1, alpha)
                cr.move_to(x, sy)
                cr.line_to(x, sy + sh)
                cr.move_to(sx, y)
                cr.line_to(sx + sw, y)
                cr.stroke()
            cr.set_source_rgba(0.55, 0.82, 1.0, 0.22)
            cr.set_line_width(1.2)
            cr.move_to(sx + sw * 0.5 - 11, sy + sh * 0.5)
            cr.line_to(sx + sw * 0.5 + 11, sy + sh * 0.5)
            cr.move_to(sx + sw * 0.5, sy + sh * 0.5 - 11)
            cr.line_to(sx + sw * 0.5, sy + sh * 0.5 + 11)
            cr.stroke()
            cr.restore()

    def _draw_stage_chrome(self, cr, stage, count):
        sx, sy, _sw, _sh = stage
        if self.preview:
            return
        label = (tr('横屏') if self.orientation_name != "portrait" else tr('竖屏')) + tr('  ·  %d 个控件') % count
        cr.save()
        layout = PangoCairo.create_layout(cr)
        desc = Pango.FontDescription()
        desc.set_family("Noto Sans CJK SC")
        desc.set_absolute_size(11.0 * Pango.SCALE)
        layout.set_font_description(desc)
        layout.set_text(label, -1)
        tw, th = layout.get_pixel_size()
        bx, by = sx + 14, sy + 12
        cr.set_source_rgba(0.04, 0.07, 0.11, 0.76 if not self.in_game else 0.58)
        _rounded_path(cr, bx, by, tw + 18, th + 10, [10, 10, 10, 10])
        cr.fill()
        cr.set_source_rgba(0.80, 0.90, 1.0, 0.72)
        cr.move_to(bx + 9, by + 5)
        PangoCairo.show_layout(cr, layout)
        cr.restore()
        if count == 0:
            self._draw_empty(cr, stage)

    def _draw_empty(self, cr, stage):
        sx, sy, sw, sh = stage
        center_x = sx + sw * 0.5
        center_y = sy + sh * 0.5
        cr.save()
        cr.set_source_rgba(0.72, 0.83, 0.95, 0.54)
        layout = PangoCairo.create_layout(cr)
        desc = Pango.FontDescription()
        desc.set_family("Noto Sans CJK SC")
        desc.set_absolute_size(17.0 * Pango.SCALE)
        layout.set_font_description(desc)
        layout.set_text(tr('当前图层还没有控件'), -1)
        tw, th = layout.get_pixel_size()
        cr.move_to(center_x - tw * 0.5, center_y - th - 6)
        PangoCairo.show_layout(cr, layout)
        desc.set_absolute_size(12.0 * Pango.SCALE)
        layout.set_font_description(desc)
        layout.set_text(tr('点击工具栏的「＋」添加控件，或先选择一个已有控件'), -1)
        tw, th = layout.get_pixel_size()
        cr.set_source_rgba(0.61, 0.72, 0.85, 0.44)
        cr.move_to(center_x - tw * 0.5, center_y + 8)
        PangoCairo.show_layout(cr, layout)
        cr.restore()

    def _draw_control(self, cr, control, stage, selected=False):
        x, y, w, h = self._control_px(control, stage)
        if w < 2 or h < 2:
            return
        radii = _corner_radii(control, w, h)
        cr.save()
        self._draw_idle_control(cr, control, x, y, w, h, radii)
        if selected:
            cr.set_source_rgba(0.36, 0.78, 1.0, 0.18)
            _rounded_path(cr, x - 3, y - 3, w + 6, h + 6, [r + 3 for r in radii])
            cr.set_line_width(6.0)
            cr.stroke()
            cr.set_source_rgba(0.46, 0.84, 1.0, 0.98)
            _rounded_path(cr, x - 1, y - 1, w + 2, h + 2, [r + 1 for r in radii])
            cr.set_line_width(2.0)
            cr.stroke()
            self._draw_handles(cr, x, y, w, h)
            self._draw_dimension_chip(cr, control, x, y, w, h, stage)
        cr.restore()

    def _draw_idle_control(self, cr, control, x, y, w, h, radii):
        kind = control.get("type", "button")
        cx, cy = x + w / 2, y + h / 2
        radius = min(w, h) / 2
        if kind == "joystick":
            for r, grey, opacity, edge, edge_alpha in (
                (radius, 64, 0.40, 180, 0.78),
                (radius * 0.40, 255, 0.82, 255, 1.0),
            ):
                cr.arc(cx, cy, r, 0, math.tau)
                cr.set_source_rgba(*([grey / 255] * 3), opacity)
                cr.fill_preserve()
                cr.set_source_rgba(*([edge / 255] * 3), edge_alpha)
                cr.set_line_width(1.25)
                cr.stroke()
            return

        semantic = (control.get("bind") or {}).get("semantic", "")
        dpad = kind == "dpad" and semantic in ("dpad", "wasd")
        if dpad:
            cw, ch = w / 3, h / 3
            gap = max(1, radius * 0.022)
            for row, glyphs in enumerate((" ▲ ", "◀ ▶", " ▼ ")):
                for col, glyph in enumerate(glyphs):
                    left, top = x + col * cw, y + row * ch
                    corners = tuple(radius * 0.28 if pos == (col, row) and r else 0
                                    for pos, r in zip(((0, 0), (2, 0), (2, 2), (0, 2)), radii))
                    _rounded_path(cr, left + gap/2, top + gap/2, cw-gap, ch-gap, corners)
                    cr.set_source_rgba(64/255, 64/255, 64/255, 0.48)
                    cr.fill_preserve()
                    cr.set_source_rgba(192/255, 192/255, 192/255, 0.38)
                    cr.set_line_width(1)
                    cr.stroke()
                    if glyph != " ":
                        self._draw_text(cr, glyph, left, top, cw, ch, (1, 1, 1, 1), "center", True, False)
            return
        if kind == "touchpad":
            radii = [h * 0.14] * 4
        _rounded_path(cr, x, y, w, h, radii)
        cr.set_source_rgba(64 / 255, 64 / 255, 64 / 255, 0.40 if kind == "touchpad" else 0.48)
        cr.fill_preserve()
        cr.set_source_rgba(192 / 255, 192 / 255, 192 / 255, 0.38)
        cr.set_line_width(2)
        cr.stroke()
        self._draw_caption(cr, control, cx, cy, w, h, 1.0)

    def _draw_caption(self, cr, control, cx, cy, w, h, alpha):
        angle = control.get("text_rotation", 0)
        cr.save()
        cr.translate(cx, cy)
        if angle:
            cr.rotate(math.radians(angle))
            if angle in (90, 270):
                w, h = h, w
        if control.get("type") == "touchpad":
            tw, th = w * 0.68, h * 0.38
        else:
            tw, th = w * 0.92, h * 0.82
        self._draw_text(cr, str(control.get("label", control.get("id", ""))),
                        -tw / 2, -th / 2, tw, th, (1, 1, 1, alpha),
                        control.get("text_align", "center"), control.get("bold", True),
                        control.get("italic", False))
        cr.restore()

    def _draw_text(self, cr, text, box_x, box_y, max_w, max_h, color, align, bold, italic):
        if not text or max_w <= 1.0 or max_h <= 1.0:
            return
        cr.save()
        cr.set_source_rgba(*color)
        layout = PangoCairo.create_layout(cr)
        desc = Pango.FontDescription()
        desc.set_family("Sans")
        desc.set_weight(Pango.Weight.BOLD if bold else Pango.Weight.NORMAL)
        desc.set_style(Pango.Style.ITALIC if italic else Pango.Style.NORMAL)
        desc.set_absolute_size(64.0 * Pango.SCALE)
        layout.set_font_description(desc)
        layout.set_text(text, -1)
        lw, lh = layout.get_pixel_size()
        if lw <= 0 or lh <= 0:
            cr.restore()
            return
        px = 64.0 * min(max_w / lw, max_h / lh)
        desc.set_absolute_size(max(2.0, px) * Pango.SCALE)
        layout.set_font_description(desc)
        tw, th = layout.get_pixel_size()
        extra = max(0, max_w - tw)
        dx = {"left": 0, "center": extra / 2, "right": extra}.get(align, extra / 2)
        cr.move_to(box_x + dx, box_y + max(0.0, (max_h - th) * 0.5))
        PangoCairo.update_layout(cr, layout)
        PangoCairo.show_layout(cr, layout)
        cr.restore()

    def _draw_handles(self, cr, x, y, w, h):
        for _mode, hx, hy in self._handle_points(x, y, w, h):
            cr.set_source_rgba(0.055, 0.12, 0.19, 0.98)
            cr.arc(hx, hy, 6.5, 0, 2 * math.pi)
            cr.fill_preserve()
            cr.set_source_rgba(0.55, 0.88, 1.0, 1.0)
            cr.set_line_width(2.0)
            cr.stroke_preserve()
            cr.set_source_rgba(0.90, 0.97, 1.0, 1.0)
            cr.arc(hx, hy, 2.4, 0, 2 * math.pi)
            cr.fill()

    def _draw_dimension_chip(self, cr, control, x, y, w, h, stage):
        sx, sy, sw, sh = stage
        text = "X %.0f  Y %.0f  W %.0f  H %.0f px" % (x - sx, y - sy, w, h)
        cr.save()
        layout = PangoCairo.create_layout(cr)
        desc = Pango.FontDescription()
        desc.set_family("Noto Sans CJK SC")
        desc.set_absolute_size(10.5 * Pango.SCALE)
        layout.set_font_description(desc)
        layout.set_text(text, -1)
        tw, th = layout.get_pixel_size()
        cw, ch = tw + 16, th + 8
        cx = max(sx + 4, min(x, sx + sw - cw - 4))
        cy = y - ch - 7
        if cy < sy + 4:
            cy = min(sy + sh - ch - 4, y + h + 7)
        cr.set_source_rgba(0.025, 0.050, 0.085, 0.94)
        _rounded_path(cr, cx, cy, cw, ch, [8, 8, 8, 8])
        cr.fill_preserve()
        cr.set_source_rgba(0.42, 0.78, 1.0, 0.50)
        cr.set_line_width(1.0)
        cr.stroke()
        cr.set_source_rgba(0.84, 0.93, 1.0, 0.95)
        cr.move_to(cx + 8, cy + 4)
        PangoCairo.show_layout(cr, layout)
        cr.restore()

    def _draw_guides(self, cr, stage):
        if not self._guides:
            return
        sx, sy, sw, sh = stage
        cr.save()
        cr.set_line_width(1.2)
        cr.set_source_rgba(1.0, 0.72, 0.30, 0.78)
        cr.set_dash([5.0, 4.0])
        for axis, pos in self._guides:
            if axis == "v":
                cr.move_to(pos, sy)
                cr.line_to(pos, sy + sh)
            else:
                cr.move_to(sx, pos)
                cr.line_to(sx + sw, pos)
            cr.stroke()
        cr.restore()
