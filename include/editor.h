/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef T2K_EDITOR_H
#define T2K_EDITOR_H
#include <stdbool.h>
#include <stddef.h>
const char *t2k_user_layout(bool create);
const char *t2k_template_target(const char *base, bool create);
const char *t2k_edit_target(const char *layout);
int t2k_editor_exec(const char *layout, const char *output, bool in_game, bool settings);
#endif
