AC_PREREQ([2.69])
AC_INIT([touch2key], [0.1.0], [], [touch2key])
AC_CONFIG_SRCDIR([src/main.c])
AC_CONFIG_HEADERS([t2k-config.h])
AM_INIT_AUTOMAKE([foreign subdir-objects -Wall])

AC_PROG_CC
AC_PROG_INSTALL

PKG_PROG_PKG_CONFIG
AC_PATH_PROG([PYTHON], [python3])
PKG_CHECK_MODULES([WAYLAND_CLIENT], [wayland-client])
PKG_CHECK_MODULES([LIBUDEV], [libudev])
PKG_CHECK_MODULES([LIBINPUT], [libinput], [
    AC_DEFINE([T2K_HAVE_LIBINPUT], [1], [Isolate native touchscreen input])
    have_libinput=yes
], [have_libinput=no])
AM_CONDITIONAL([HAVE_LIBINPUT], [test "x$have_libinput" = xyes])
AC_PATH_PROG([WAYLAND_SCANNER], [wayland-scanner])
AS_IF([test -z "$WAYLAND_SCANNER"], [
    AC_MSG_ERROR([wayland-scanner not found])
])

dnl Optional nested labwc backend and LD_PRELOAD scale shim.
AC_ARG_ENABLE([nested-fallback],
    [AS_HELP_STRING([--disable-nested-fallback],
                    [omit all nested compositor fallback backends and the scale shim])],
    [], [enable_nested_fallback=yes])
if test "x$enable_nested_fallback" != "xno"; then
    enable_nested_fallback=yes
    AC_DEFINE([T2K_ENABLE_NESTED_LABWC], [1],
              [Define to enable the nested labwc compositor backend])
    AC_DEFINE([T2K_ENABLE_NESTED_FALLBACK], [1],
              [Define to enable nested labwc fallback support and scale shim])
fi
AM_CONDITIONAL([ENABLE_NESTED_FALLBACK], [test "x$enable_nested_fallback" = "xyes"])

have_x11=no
AC_CHECK_HEADER([X11/Xlib.h], [
    AC_CHECK_LIB([X11], [XOpenDisplay], [have_x11=yes], [have_x11=no])
])
AM_CONDITIONAL([HAVE_X11], [test "x$have_x11" = "xyes"])

AC_MSG_NOTICE([touch2key configuration summary:])
AC_MSG_NOTICE([  Nested fallback backends:  $enable_nested_fallback])
AC_MSG_NOTICE([  Native touch isolation: $have_libinput])
AC_MSG_NOTICE([  X11/XWayland hover probe:  $have_x11])

AC_CONFIG_FILES([Makefile])
AC_OUTPUT
