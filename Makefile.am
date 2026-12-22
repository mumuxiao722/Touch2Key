# SPDX-License-Identifier: GPL-3.0-only

AM_CPPFLAGS = \
	-I$(top_srcdir)/include \
	-I$(top_builddir) \
	-I$(top_builddir)/protocols \
	-I$(top_srcdir)/third_party/usbip-server/include \
	-I$(top_srcdir)/third_party/usbip-server/src/lib \
	-DT2K_EDITOR_DIR=\"$(pkgdatadir)/editor\" \
	-DT2K_DEFAULT_CONFIG_PATH=\"$(pkgdatadir)/layouts/default.json\"

AM_CFLAGS = \
	-std=c11 -Wall -Wextra -Wno-unused-parameter \
	$(WAYLAND_CLIENT_CFLAGS) $(LIBUDEV_CFLAGS) $(LIBINPUT_CFLAGS)

proto_headers = \
	protocols/wlr-layer-shell-unstable-v1-client-protocol.h \
	protocols/xdg-shell-client-protocol.h \
	protocols/wlr-virtual-pointer-unstable-v1-client-protocol.h \
	protocols/xdg-output-unstable-v1-client-protocol.h \
	protocols/viewporter-client-protocol.h \
	protocols/relative-pointer-unstable-v1-client-protocol.h \
	protocols/pointer-constraints-unstable-v1-client-protocol.h \
	protocols/wlr-foreign-toplevel-management-unstable-v1-client-protocol.h
proto_sources = \
	protocols/wlr-layer-shell-unstable-v1-protocol.c \
	protocols/xdg-shell-protocol.c \
	protocols/wlr-virtual-pointer-unstable-v1-protocol.c \
	protocols/xdg-output-unstable-v1-protocol.c \
	protocols/viewporter-protocol.c \
	protocols/relative-pointer-unstable-v1-protocol.c \
	protocols/pointer-constraints-unstable-v1-protocol.c \
	protocols/wlr-foreign-toplevel-management-unstable-v1-protocol.c

BUILT_SOURCES = $(proto_headers)
CLEANFILES = $(BUILT_SOURCES) $(proto_sources) libtouch2key-wlscale.so

protocols/%-client-protocol.h: $(srcdir)/protocols/%.xml
	$(AM_V_GEN)$(MKDIR_P) protocols
	$(WAYLAND_SCANNER) client-header $< $@

protocols/%-protocol.c: $(srcdir)/protocols/%.xml
	$(AM_V_GEN)$(MKDIR_P) protocols
	$(WAYLAND_SCANNER) private-code $< $@

common_sources = \
	src/editor.c include/editor.h \
	src/util.c \
	src/json.c \
	src/semantics.c \
	src/config.c \
	src/state.c \
	src/worker.c \
	src/output.c \
	src/input.c \
	src/render.c \
	src/probe.c \
	src/overlay.c \
	src/session.c \
	src/sway.c \
	src/vtouch.c \
	src/usbip.c \
	src/haptic.c

if HAVE_LIBINPUT
common_sources += src/blocked_touch.c include/blocked_touch.h
endif

bin_PROGRAMS = touch2key touch2key-te-worker touch2key-usbip-helper

editordir = $(pkgdatadir)/editor
dist_editor_DATA = editor/editor.py editor/panels.py editor/canvas.py editor/quick_menu.py editor/i18n.py

desktopdir = $(datadir)/applications
dist_desktop_DATA = data/touch2key.desktop
icondir = $(datadir)/icons/hicolor/256x256/apps
dist_icon_DATA = data/icons/hicolor/256x256/apps/touch2key.png
langdir = $(pkgdatadir)/lang
dist_lang_DATA = \
	lang/zh_CN.json \
	lang/zh_TW.json \
	lang/en_US.json \
	lang/ja_JP.json \
	lang/ko_KR.json \
	lang/fr_FR.json \
	lang/de_DE.json \
	lang/es_ES.json \
	lang/ru_RU.json

layoutsdir = $(pkgdatadir)/layouts
dist_layouts_DATA = \
	layouts/default.json \
	layouts/xbox-uinput.json \
	layouts/ps4.json \
	layouts/ps5.json \
	layouts/switch.json \
	layouts/xbox-usbip.json

touch2key_SOURCES = src/main.c $(common_sources)
nodist_touch2key_SOURCES = $(proto_sources)
if ENABLE_NESTED_FALLBACK
touch2key_SOURCES += src/appchooser.c
endif
touch2key_LDADD = \
	$(WAYLAND_CLIENT_LIBS) $(LIBUDEV_LIBS) $(LIBINPUT_LIBS) \
	-lpthread -lm -ldl

touch2key_te_worker_SOURCES = src/te_worker.c src/util.c include/te_ipc.h include/util.h
touch2key_te_worker_LDADD = -lpthread

touch2key_usbip_helper_SOURCES = \
	helper/usbip_helper.c \
	helper/usbip_profiles.c \
	third_party/usbip-server/src/lib/tcpip_server.c \
	third_party/usbip-server/src/lib/usbip_device.c \
	third_party/usbip-server/src/lib/usbip_protocol.c \
	third_party/usbip-server/src/lib/usbip_server.c
touch2key_usbip_helper_CPPFLAGS = $(AM_CPPFLAGS) -D_GNU_SOURCE
touch2key_usbip_helper_LDADD = -lpthread -lm

if ENABLE_NESTED_FALLBACK
all-local: libtouch2key-wlscale.so

libtouch2key-wlscale.so: $(srcdir)/src/wlscale_shim.c protocols/xdg-shell-client-protocol.h protocols/relative-pointer-unstable-v1-client-protocol.h
	$(AM_V_CCLD)$(CC) $(DEFS) $(DEFAULT_INCLUDES) $(AM_CPPFLAGS) $(CPPFLAGS) \
		$(AM_CFLAGS) $(CFLAGS) -fPIC -shared \
		$(srcdir)/src/wlscale_shim.c \
		protocols/relative-pointer-unstable-v1-protocol.c \
		-o $@ $(WAYLAND_CLIENT_LIBS) -ldl

install-exec-local: libtouch2key-wlscale.so
	$(MKDIR_P) "$(DESTDIR)$(bindir)"
	$(INSTALL_PROGRAM) libtouch2key-wlscale.so "$(DESTDIR)$(bindir)/libtouch2key-wlscale.so"

uninstall-local:
	rm -f "$(DESTDIR)$(bindir)/libtouch2key-wlscale.so"
endif

check_PROGRAMS = test_touch2key touch_inject
noinst_PROGRAMS = hover_probe mouse_inject
if HAVE_X11
noinst_PROGRAMS += hover_probe_x11
endif
test_touch2key_SOURCES = tests/test_main.c $(common_sources)
nodist_test_touch2key_SOURCES = $(proto_sources)
if ENABLE_NESTED_FALLBACK
test_touch2key_SOURCES += src/appchooser.c
endif
test_touch2key_LDADD = \
	$(WAYLAND_CLIENT_LIBS) $(LIBUDEV_LIBS) $(LIBINPUT_LIBS) \
	-lpthread -lm -ldl

touch_inject_SOURCES = tests/touch_inject.c
mouse_inject_SOURCES = tests/mouse_inject.c

hover_probe_SOURCES = tests/hover_probe.c
nodist_hover_probe_SOURCES = \
	protocols/xdg-shell-protocol.c \
	protocols/relative-pointer-unstable-v1-protocol.c \
	protocols/pointer-constraints-unstable-v1-protocol.c
hover_probe_LDADD = $(WAYLAND_CLIENT_LIBS) -lm

if HAVE_X11
hover_probe_x11_SOURCES = tests/hover_probe_x11.c
hover_probe_x11_LDADD = -lX11 -lm
REGRESSION_PROBE = hover_probe_x11
endif

check_PROGRAMS += test_actions
test_actions_SOURCES = tests/test_actions.c $(common_sources)
if ENABLE_NESTED_FALLBACK
test_actions_SOURCES += src/appchooser.c
endif
nodist_test_actions_SOURCES = $(proto_sources)
test_actions_LDADD = $(test_touch2key_LDADD)

EXTRA_DIST = tests/input-targets.json tests/editor_live.py tests/actions_live.py tests/regression.py tests/input_options.py

.PHONY: check-regression
check-regression: touch2key hover_probe mouse_inject touch_inject $(REGRESSION_PROBE)
	$(PYTHON) $(srcdir)/tests/regression.py --root $(abs_builddir)

TESTS = test_touch2key test_actions
