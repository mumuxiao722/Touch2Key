%global debug_package %{nil}

Name:           touch2key
Version:        0.1.1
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
* Thu Dec 24 2026 touch2key maintainers <noreply@example.invalid> - 0.1.1-1
- Reduce overlay redraw and SHM upload work with cached controls,
  persistent double buffering and partial damage updates
- Restore analog WASD joystick rendering
- Allow software cursor hotspot to reach right and bottom screen edges
- Avoid redundant input-region commits in nested sessions
- Add WASD diagonal and incremental renderer tests

* Tue Dec 22 2026 touch2key maintainers <noreply@example.invalid> - 0.1.0-1
- Initial release
