%global debug_package %{nil}

Name:           touch2key
Version:        0.1.3
Release:        1%{?dist}
Summary:        Touchscreen input overlay for Wayland
URL:            https://github.com/mumuxiao722/Touch2Key
License:        GPL-3.0-only AND GPL-2.0-or-later AND MIT
Source0:        %{name}-%{version}.tar.gz

BuildRequires:  gcc
BuildRequires:  make
BuildRequires:  autoconf
BuildRequires:  automake
BuildRequires:  pkgconf-pkg-config
BuildRequires:  pkgconfig(wayland-client)
BuildRequires:  pkgconfig(wayland-scanner)
BuildRequires:  pkgconfig(libudev)
BuildRequires:  pkgconfig(libinput)
BuildRequires:  pango
BuildRequires:  cairo

Requires:       python3
Requires:       python3-gobject
Requires:       python3-cairo
Requires:       gtk4
Requires:       pango

# Optional nested compositor backend (used on compositors without layer-shell).
Recommends:     labwc

%description
Touch2Key turns a touchscreen into keyboard, mouse and virtual gamepad
controls on Linux Wayland sessions. It includes a GTK4 layout editor,
multi-language UI, USB/IP controller support and a nested labwc fallback
backend for compositors without wlr-layer-shell support.

%prep
%autosetup

%build
autoreconf -fiv
%configure --disable-dependency-tracking
%make_build

%check
%make_build check

%install
%make_install
install -d %{buildroot}%{_licensedir}/%{name}
install -pm 0644 LICENSE %{buildroot}%{_licensedir}/%{name}/LICENSE
install -pm 0644 LICENSE.GPL-2.0 %{buildroot}%{_licensedir}/%{name}/LICENSE.GPL-2.0
install -pm 0644 helper/LICENSE.GKMD %{buildroot}%{_licensedir}/%{name}/LICENSE.GKMD
install -pm 0644 third_party/usbip-server/LICENSE %{buildroot}%{_licensedir}/%{name}/LICENSE.usbip-server

%files
%{_bindir}/touch2key
%{_bindir}/touch2key-te-worker
%{_bindir}/touch2key-usbip-helper
%{_bindir}/libtouch2key-wlscale.so
%{_datadir}/%{name}/
%{_datadir}/applications/%{name}.desktop
%{_datadir}/icons/hicolor/256x256/apps/%{name}.png
%license %{_licensedir}/%{name}/LICENSE
%license %{_licensedir}/%{name}/LICENSE.GPL-2.0
%license %{_licensedir}/%{name}/LICENSE.GKMD
%license %{_licensedir}/%{name}/LICENSE.usbip-server

%changelog
* Fri Dec 25 2026 touch2key maintainers <noreply@example.invalid> - 0.1.3-1
- Restore keyboard focus to globally-active XWayland games after closing the
  QuickMenu/editor by temporarily enabling WM_HINTS input for the captured
  window, so WASD/ESC and other simulated keys reach the game again
* Fri Dec 25 2026 touch2key maintainers <noreply@example.invalid> - 0.1.2-1
- Detect fully transparent XWayland cursors as pointer-lock camera mode
  (fixes GLFW camera controls)
- Preserve XWayland focus while the in-game GTK UI is open so fullscreen
  GLFW/X11 games do not auto-minimize and hand focus to their launcher
- Restore the previous game window when the UI closes
- Keep nested touchpad camera movement relative-only so pointer-locked
  games do not shake/tear or snap the cursor back to the screen centre
- Hand the pointer to the in-game GTK UI while editing and avoid full-screen
  overlay damage when camera controls switch
- Run the native Sway in-game UI as an unmanaged XWayland surface so it
  cannot deactivate and auto-iconify a fullscreen X11 game
- Add a QuickMenu window switcher and nested labwc Alt+Tab bindings
- Add a QuickMenu application launcher and mouse buttons in the send-keys
  panel; hide switcher/launcher on native Sway layer-shell QuickMenu
- Keep touchpad-relative drags in QuickMenu while making short taps click
  the visible menu button under the finger
- Disable nested wlroots explicit sync to avoid XWayland flicker/tearing
- Track direct-touch cursor in modes 2/3, drop numeric prefixes from
  touch-mode buttons, split QuickMenu touchpad input into direct panel touches
  plus relative touchpad/tap-click elsewhere, apply hide-on-touch/idle
  auto-hide plus the same X cursor skin inside QuickMenu and the editor, and
  hide the cursor in buttons-only mode under the GTK4 QuickMenu without a
  hide-on-touch switch
- Release XWayland focus/pointer lock after the in-game UI closes so switching
  to another window frees the cursor for that window, update the QuickMenu
  window list live as windows appear or disappear, keep the software cursor
  visible while a native Wayland window is focused (without overwriting the
  software cursor image from the unfocused XWayland cursor), avoid reactivating
  the previous window during a window switch, disable the nested labwc root
  desktop menu so blank-area clicks do not open the compositor menu, keep
  XWayland WM_STATE normal when labwc hides a minimized view and drop the
  duplicate FocusOut minimize right after restoring it so GLFW games can be
  restored reliably, and make Open Window invoke the system application
  chooser and launch entries via gio/desktop-file activation

* Thu Dec 24 2026 touch2key maintainers <noreply@example.invalid> - 0.1.1-1
- Reduce overlay redraw and SHM upload work with cached controls,
  persistent double buffering and partial damage updates
- Restore analog WASD joystick rendering
- Allow software cursor hotspot to reach right and bottom screen edges
- Avoid redundant input-region commits in nested sessions
- Add WASD diagonal and incremental renderer tests

* Tue Dec 22 2026 touch2key maintainers <noreply@example.invalid> - 0.1.0-1
- Initial release
