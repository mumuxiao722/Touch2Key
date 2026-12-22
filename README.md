# Touch2Key

[中文版](README_CN.md)

<p align="center">
  <img src="data/icons/hicolor/256x256/apps/touch2key.png" alt="Touch2Key icon" width="128" height="128">
</p>

[![License: GPL-3.0-only](https://img.shields.io/badge/license-GPL--3.0--only-blue.svg)](LICENSE)

Touch2Key turns a touchscreen into a keyboard, mouse and virtual gamepad
overlay for Linux Wayland sessions. It provides a GTK4 layout editor, a
draggable in-session menu, touch-mode switching, on-screen controls, keyboard
and mouse emulation, Xbox 360 uinput and USB/IP virtual controllers, and a
nested labwc fallback for compositors without `wlr-layer-shell`.

Layouts are versioned JSON files and can be edited live from the session.

## Compositor support

| Desktop / compositor | Status | How it runs |
| --- | --- | --- |
| **Sway** | Supported (tested on Sway) | Native `zwlr_layer_shell_v1` overlay (`--backend native_layer_shell`, selected automatically when available). Sway IPC is used for touch/pointer seat isolation and output coordination. |
| **GNOME** | Supported via nested labwc | GNOME/Mutter does not provide `wlr-layer-shell`; Touch2Key runs the session inside a nested **labwc** compositor (`--backend nested_labwc`, selected automatically when `labwc` is installed). |
| **KWin, Hyprland, Niri, other compositors** | **Not tested yet; awaiting future support** | Not verified and not officially supported at this time. |

> Sway uses `native_layer_shell`; its IPC integration for seat isolation and
> output coordination is automatic when available. Sway support requires
> `zwlr_layer_shell_v1` and `zwlr_virtual_pointer_manager_v1` from the
> compositor, plus `swaymsg` available. GNOME support requires the `labwc`
> executable; the Fedora package recommends it. For any other compositor, run
> `touch2key probe` first to see which Wayland globals are available.

## Features

### Touch overlay and input

- **Transparent Wayland touch overlay** — on-screen controls are drawn over
  the running application and consume touch input without grabbing physical
  touchscreens directly. Multiple controls can be operated with different
  fingers at the same time.
- **Keyboard emulation** — single keys, 2-to-4-key combinations with a
  configurable chord delay, and four-direction keyboard groups (for example
  WASD) for on-screen joysticks and D-pads.
- **Mouse emulation** — left, right and middle buttons, wheel up/down,
  hold-and-drag mouse buttons that follow the finger, and a touchpad worker
  supporting tap-to-click, two-finger right click, double-tap right click,
  tap-drag and relative pointer motion.
- **Gamepad emulation** — analog sticks, 8-way D-pad with direction hysteresis,
  analog triggers, face/shoulder/guide/utility buttons, touchpad click, mic
  mute and capture controls. Controllers can be provided through Xbox 360
  uinput, Xbox 360 USB/IP, DualShock, DualSense and Switch Pro USB/IP backends.
- **Per-control tuning** — deadzone, stick sensitivity, direction hysteresis,
  swipe threshold and slip margin, toggle latch, hold-to-repeat interval,
  draggable controls, and label text styling, alignment and rotation.
- **Layouts and scenes** — independent landscape and portrait orientations,
  per-layout touch mode and pointer options, layers with `always`, `gui` or
  `camera` visibility, layer switch buttons and versioned JSON layout files.

### Touch modes

The session menu can switch the current layout between three touch modes; the
choice is saved back to that layout:

1. **Touchpad** (`touchpad`) — touches on empty areas move the pointer like a
   touchpad, with tap-to-click, two-finger right click and optional tap-drag.
2. **Direct touch** (`touchscreen`) — tapping positions the cursor and clicks;
   dragging in the camera area turns the camera.
3. **Button-only** (`touchscreen_blocked`) — only touches on screen controls
   are handled; touches outside controls are swallowed while an external mouse
   still works.

### Controls and control conventions

- **Control types** — buttons, joysticks, D-pads, touchpads, layer switches
  and a fixed GUI key. Controls can be bound to keyboard, mouse or gamepad
  inputs, or to session actions such as opening the editor or exiting.
- **Add control menu** — the **Joystick** and **D-pad** entries open a
  second-level menu to choose a **gamepad** (analog stick or D-pad) or
  **keyboard** (WASD-style four-direction) implementation. The same menu
  contains the fixed **GUI** key.
- **Scene visibility** — every control and layer can be shown always, only in
  the GUI scene, or only in the camera scene. Layer switch buttons can show or
  hide groups of controls on demand.
- **Session menu key** — a draggable key with all four rounded corners that
  opens the in-session management menu.
- **Fixed GUI key** — hides or shows overlay controls. It is rectangular,
  non-draggable, always has four rounded corners that cannot be changed, and
  can be added from **Add control → GUI**.
- **Rounded corners** — all rounded corners use the same radius. Every
  editable control has four independent switches ordered **top-left →
  bottom-left → top-right → bottom-right**; layouts without a `corners` field
  default to all four corners rounded.

### Session menu and layout management

- Switch between layouts, reload the current layout, create a new layout from
  the current one (and switch to it immediately), duplicate layouts, or delete
  user layouts after confirmation. Deletion uses the desktop trash and falls
  back to a per-directory trash when unavailable.
- Switch the current layout between the three touch modes; the selected mode
  is saved automatically with that layout.
- Open **Edit controls** or **Edit layout**, send key values to the active
  window when enabled, change the interface language, and confirm exit.
- If a game or application was launched as a managed child process with
  `--launch`, the exit action can end the game together with Touch2Key; without
  `--launch`, an externally started game keeps running.

### Layout editor

The GTK4 + Cairo/Pango editor is opened with `touch2key edit [LAYOUT.json]`
or from the in-session menu. It supports:

- landscape and portrait orientations, layers, scene visibility and per-layout
  settings, with undo/redo, selection, drag, resize, copy/duplicate, delete,
  reorder, alignment and keyboard/pointer binding editing;
- a control inspector with label text, alignment, rotation, corners, scene
  visibility, input binding, key combinations, controller selection and
  behavior options (toggle, follow-mouse, swipe, repeat, deadzone, sensitivity
  and hysteresis);
- live preview for the GUI or camera scene, an optional background PNG, and
  template switching through an in-canvas overlay panel (clicking outside or
  pressing `Esc` closes it);
- adding controls from a unified **Add control** menu. The **Joystick** and
  **D-pad** entries open a second-level menu to choose a **gamepad** or
  **keyboard** implementation;
- a floating copy/delete toolbar kept inside the visible canvas area, never
  overlapping the left or right panels;
- saving that validates the layout first and atomically replaces the target
  file. Invalid or partial edits are rejected, and session edits reload in the
  running overlay without restarting it.

Layout files are copied from the layout templates into
`$XDG_CONFIG_HOME/touch2key/` (usually `~/.config/touch2key/`) under stable
hashed names when edited.

### Pointer, touchpad and gesture options

Each layout stores its own pointer preferences: idle cursor auto-hide delay,
hide-on-touch behavior, touchpad tap-to-click, two-finger right click,
double-tap right click, tap-to-click dragging and double-tap timing. A gesture
engine can be enabled globally with separate GUI and camera defaults; tap and
hold actions (left, right or none) and hold times can be overridden by up to 32
window rules matched by application ID or window title.

### Session integration and recovery

- **Native Sway session** — the layer-shell overlay uses Sway IPC to isolate
  physical touch/pointer devices and virtual input devices onto separate
  seats, restores seat configuration on normal exit or through a crash guard,
  and pauses input injection around session lock/unlock.
- **Display changes** — output hotplug, mode, scale, transform and layout
  changes are detected and reapplied to the overlay and touch mappings.
- **Nested labwc session** — private labwc compositor with optional fractional
  scale mapping to the host output, persistent XWayland for Steam/Wine/Proton
  clients, optional `ibus-wayland` input-method bridging, and an application
  chooser when `--launch` is omitted.
- **Managed child process** — `--launch "CMD"` works in any backend: Touch2Key
  starts `CMD` as its child, tracks it as the managed game and can terminate it
  when exiting.
- **Live reload and validation** — layout switching, touch-mode changes and
  editor saves are validated before being applied; rejected edits leave the
  active input state untouched.

### Interface languages

The UI follows the system locale by default. A manual language can be chosen
in the editor or session menu.

Supported locales: `zh_CN`, `zh_TW`, `en_US`, `ja_JP`, `ko_KR`, `fr_FR`,
`de_DE`, `es_ES`, `ru_RU`.

### USB/IP gamepads and vibration

USB/IP is optional. `touch2key probe` reports which requirement is missing if
USB/IP gamepads cannot be used:

| Missing / condition | What happens |
| --- | --- |
| Kernel has no `vhci_hcd` support (no loaded controller and no module file) | USB/IP gamepad options are unavailable and greyed out in the editor; layouts that do not use USB/IP still work. |
| `touch2key-usbip-helper` is missing or unusable | USB/IP gamepad options are unavailable and greyed out in the editor. |
| No free `vhci_hcd` port | USB/IP gamepads cannot be added; existing non-USB/IP controls still work. |
| No permission and `pkexec` is unavailable | USB/IP gamepad options are unavailable and greyed out in the editor. |
| No polkit authentication agent, or authorization is cancelled/fails | Keyboard, mouse and uinput sessions still start; USB/IP gamepads cannot be attached, and selecting/using one fails with an error. |
| A layout that requires USB/IP is started while USB/IP is unavailable | Touch2Key exits with a clear error instead of starting without the gamepad. |

**Xbox 360 (uinput)** does not need USB/IP. The vibration switch can be
enabled for USB/IP gamepads; for Xbox 360 (uinput) it is unavailable and forced
off because the device has no force-feedback interface.

## Requirements

Runtime:

- Linux Wayland session
- Sway with layer-shell and virtual-pointer support, or GNOME with `labwc`
  installed (nested session)
- `python3`, PyGObject (`python3-gi` / `python3-gobject`), Cairo Python
  bindings, GTK4, Pango and PangoCairo
- `libwayland-client`, `libinput`, `libudev`
- write access to `/dev/uinput` and read access to input event devices
  (typically membership in the `uinput`/`input` groups or equivalent udev
  rules)
- for USB/IP: kernel `vhci_hcd` support, `touch2key-usbip-helper`, and `pkexec`
  with a polkit authentication agent

Optional:

- `labwc` — required for GNOME / nested labwc fallback
- `ibus-wayland` — optional IME bridge for nested labwc sessions
- `zenity`, `yad`, `kdialog`, `rofi`, `wofi` or `fuzzel` — application
  chooser for nested labwc when `--launch` is not given
- `polkit` agent — required to authorize USB/IP gamepad attachment

Check the current session with:

```sh
touch2key probe
```

The output prints touchscreen, `/dev/uinput`, layer-shell, virtual-pointer,
Sway IPC, labwc, USB/IP and selected-backend details.

## Install

Release packages are built by CI for `x86_64` and `arm64`:

| Format | Architectures | Notes |
| --- | --- | --- |
| RPM | `x86_64`, `aarch64` | Built in a Fedora container from `packaging/touch2key.spec`; recommends `labwc` |
| DEB | `amd64`, `arm64` | Built in the CI workflow from `packaging/DEBIAN/` using `dpkg-deb` |

Fedora:

```sh
sudo dnf install ./touch2key-*.x86_64.rpm        # or *.aarch64.rpm
```

Debian / Ubuntu:

```sh
sudo apt install ./touch2key_*_amd64.deb         # or *_arm64.deb
```

### Build from source

Fedora build dependencies:

```sh
sudo dnf install gcc make autoconf automake pkgconf-pkg-config \
  wayland-devel systemd-devel libinput-devel
# Runtime dependencies for the editor:
sudo dnf install python3 python3-gobject python3-cairo gtk4 pango
# Optional nested fallback:
sudo dnf install labwc
```

Debian / Ubuntu build dependencies:

```sh
sudo apt install build-essential autoconf automake pkg-config \
  libwayland-dev libwayland-bin libudev-dev libinput-dev libx11-dev \
  python3 python3-gi python3-gi-cairo python3-cairo \
  gir1.2-gtk-4.0 gir1.2-pango-1.0 libgtk-4-1 libpango-1.0-0 libcairo2
# Optional nested fallback:
sudo apt install labwc
```

Then:

```sh
autoreconf -fiv
./configure
make -j"$(nproc)"
make check
sudo make install
```

`./configure --disable-nested-fallback` omits the nested labwc backend and the
`libtouch2key-wlscale.so` LD_PRELOAD shim. `make check` runs the C unit tests
(`test_touch2key`, `test_actions`). `make check-regression` runs additional
integration tests and requires a prepared Wayland/nested test environment.

### CI, packaging and releases

Packaging metadata lives under `packaging/` (`packaging/DEBIAN/` for Debian and
`packaging/touch2key.spec` for RPM). `.github/workflows/ci.yml` builds an
`.rpm` in a Fedora container and a `.deb` from the `packaging/DEBIAN/` staging
files on Ubuntu 24.04 runners for both `x86_64`/`amd64` and `arm64`/`aarch64`,
runs `make check`, uploads the packages as workflow artifacts, and creates a
GitHub Release with all four packages when a `v*` tag is pushed. The workflow
runs on pushes, pull requests and manual dispatch.

## Usage

```sh
touch2key probe
touch2key validate [LAYOUT.json]
touch2key edit [LAYOUT.json]
touch2key run [options]
```

Common `run` options:

| Option | Description |
| --- | --- |
| `--launch "CMD"` | Run `CMD` as a child process managed by Touch2Key in any backend (native layer-shell or nested labwc); the session menu can then end the game together with Touch2Key. |
| `--backend auto\|native_layer_shell\|nested_labwc` | Select the backend explicitly; `auto` is the default. |
| `--resolution WxH` | Requested inner output mode for nested labwc (ignored with a warning where unsupported). |

Examples:

```sh
# Sway: native layer-shell overlay (Sway IPC integration is automatic)
touch2key run --backend native_layer_shell

# GNOME: nested labwc session running a game/application
touch2key run --backend nested_labwc --launch "my-game"

# Auto: launch and manage the game as a child process
touch2key run --launch "my-game"
```

On GNOME (or any host without `wlr-layer-shell`), `--backend nested_labwc`
launches labwc in a nested Wayland session. If `--launch` is omitted, an
application chooser is opened (`zenity`, `yad`, `kdialog`, `rofi`, `wofi` or
`fuzzel`). The desktop launcher `touch2key.desktop` runs `touch2key run`.

The overlay can be edited live: open the session menu, choose **Edit controls**
or **Edit layout**, save, and the running session reloads the validated layout.

## Configuration and paths

| Path | Purpose |
| --- | --- |
| `~/.config/touch2key/` (or `$XDG_CONFIG_HOME/touch2key/`) | User layout copies and `settings.json` |
| `~/.config/touch2key/settings.json` | Saved UI language (`"auto"` or a locale code) |
| `/usr/share/touch2key/layouts/` | Layout files |
| `/usr/share/touch2key/editor/` | Editor Python modules |
| `/usr/share/touch2key/lang/` | Translation files |

Layouts use schema `touch2key.layout`, version `1`, with `orientations`
(`landscape`, `portrait`), layers, controls, device bindings, visibility
scenes, touch mode, pointer/gesture options and controller definitions.

## Third-party projects and licenses

Touch2Key is distributed under **GPL-3.0-only**, but it includes or adapts
third-party code and protocol definitions that keep their own licenses. The
original license files are installed with the packages and kept in the
repository.

### Borrowed / vendored code and data

| Project | Author / source | License | Used in Touch2Key |
| --- | --- | --- | --- |
| **usbip-server** | Fredrik Andersson — <https://github.com/freand76/usbip-server> | MIT (`third_party/usbip-server/LICENSE`) | Subset of the USB/IP device server under `third_party/usbip-server/` (`include/` and `src/lib/`). Local changes add per-device speed/bus IDs, full-speed polling, non-blocking latest-state reports and OS-assigned ports; see `third_party/usbip-server/README.touch2key.md`. |
| **GKMD** | 4zyz4 — <https://github.com/4zyz4/GKMD> | MIT (`helper/LICENSE.GKMD`) | Input-only USB/IP gamepad descriptors, HID report layouts and Sony feature-report response tables in `helper/usbip_profiles.c`, `helper/usbip_profiles.h` and `helper/sony_features.h`. |
| **HIDMaestro** | hifihedgehog — <https://github.com/hifihedgehog/HIDMaestro> | MIT (`helper/LICENSE.GKMD`) | Upstream project from which GKMD is derived (GKMD is modified from HIDMaestro 1.5.1); attribution is preserved for the derived descriptor/report data. |
| **TouchpadEmulator** | Adam Honse (CalcProgrammer1) — <https://gitlab.com/CalcProgrammer1/TouchpadEmulator> | GPL-2.0-or-later (`LICENSE.GPL-2.0`) | `src/te_worker.c` and `include/te_ipc.h` are forked from `TouchpadEmulator.c` and adapted into a controlled touchpad worker with Unix-socket IPC. |
| **Wayland protocol XML** | wlroots — <https://gitlab.freedesktop.org/wlroots/wlroots>; wayland-protocols — <https://gitlab.freedesktop.org/wayland/wayland-protocols> | MIT (copyright and permission notices in each XML) | Generated client protocol code from `protocols/`: wlroots provides `wlr-layer-shell`, `wlr-virtual-pointer` and `wlr-foreign-toplevel-management`; wayland-protocols provides `xdg-shell`, `xdg-output`, `viewporter`, `relative-pointer` and `pointer-constraints`. |

### Inspiration and reference projects

- **ZalithLauncher2** (<https://github.com/ZalithLauncher/ZalithLauncher2>) — the
  inspiration behind Touch2Key and the main reference for its layout editor and
  button/control functionality. It is licensed under GPL-3.0.
- **TouchController** (<https://github.com/TouchController/TouchController>) — a
  similar touch-control project for Minecraft: Java Edition (LGPL-3.0-or-later).
  It does not support XWayland; Touch2Key was developed to address that pain
  point while also supporting games beyond Minecraft.

### Referenced projects and external dependencies

These projects are used as runtime components, protocols or build/runtime
dependencies; their source code is not copied into this repository unless
listed above:

- **Sway** (<https://swaywm.org/>) — layer-shell compositor target and Sway
  IPC integration; `swaymsg` and Sway IPC commands are invoked at runtime.
- **labwc** (<https://github.com/labwc/labwc>) — external nested compositor
  launched for GNOME and other compositors without native layer-shell.
- **Wayland**, **libinput**, **libudev/systemd**, **Linux uinput**, **USB/IP**
  and the kernel `vhci_hcd` driver — platform interfaces for input, devices
  and virtual controllers.
- **GTK4**, **Cairo**, **Pango/PangoCairo**, **PyGObject** and **Python 3** —
  editor, quick menu and rendering UI.
- **ibus-wayland** (optional) — IME bridge for nested sessions.
- **Xwayland** (supplied by the compositor) — used by nested labwc sessions
  for X11/Proton applications when available.

The Touch2Key icon and the menu glyph drawn by `src/render.c` are original
assets; no third-party image assets are included.

## License

The main Touch2Key code is licensed under **GPL-3.0-only** (see `LICENSE`).
Third-party portions remain under their respective licenses: **GPL-2.0-or-later**
(`LICENSE.GPL-2.0`), **MIT** (`helper/LICENSE.GKMD` and
`third_party/usbip-server/LICENSE`), and the per-file notices in
`protocols/*.xml`. See **Third-party projects and licenses** above for the
exact file mapping.
