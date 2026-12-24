/* Headless software renderer for the transparent read-only overlay.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_RENDER_H
#define T2K_RENDER_H

#include <stdint.h>
#include <stdbool.h>
#include "state.h"

/* Render premultiplied ARGB8888 pixels into pixels[w*h]. */
void t2k_render_frame(const struct t2k_snap *snap, uint32_t *pixels, int w, int h);
/* Caller supplies a transparent (zero-filled) buffer. */
void t2k_render_frame_on_clear_buffer(const struct t2k_snap *snap, uint32_t *pixels, int w, int h);
/* Incrementally update pixels (which must contain the previous frame rendered
 * from prev) to match cur. Returns true and the dirty buffer rectangle when
 * pixels may have changed; on structural changes the whole frame is redrawn. */
bool t2k_render_frame_delta(const struct t2k_snap *prev,
                            const struct t2k_snap *cur,
                            uint32_t *pixels, int w, int h,
                            int *dx, int *dy, int *dw, int *dh);
/* True if Pango/Cairo real-text backend is available. */
bool t2k_text_is_pango(void);

#endif
