/* Simple desktop-application chooser used only when the nested compositor
 * fallback needs an application command. SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_APPCHOOSER_H
#define T2K_APPCHOOSER_H

#include <stddef.h>

/* Scan XDG .desktop entries, ask the available graphical chooser for one,
 * and return a shell command string for the selected application.
 * Returns NULL if cancelled or unavailable, with err filled when possible. */
char *t2k_choose_application(char *err, size_t errlen);

#endif
