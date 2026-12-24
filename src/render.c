/* SPDX-License-Identifier: GPL-3.0-only */
#include "render.h"
#include "util.h"
#include <ctype.h>
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct fb {
    uint32_t *px;
    int w, h;
};

static uint32_t col_rgba(double r, double g, double b, double a)
{
    if (r < 0) r = 0; if (r > 255) r = 255;
    if (g < 0) g = 0; if (g > 255) g = 255;
    if (b < 0) b = 0; if (b > 255) b = 255;
    if (a < 0) a = 0; if (a > 1) a = 1;
    unsigned A = (unsigned)lround(a * 255.0);
    unsigned R = (unsigned)lround(r * a);
    unsigned G = (unsigned)lround(g * a);
    unsigned B = (unsigned)lround(b * a);
    if (R > 255) R = 255;
    if (G > 255) G = 255;
    if (B > 255) B = 255;
    return (A << 24) | (R << 16) | (G << 8) | B;
}

static inline void fb_blend(struct fb *fb, int x, int y, uint32_t src_premul, double cov)
{
    if (x < 0 || y < 0 || x >= fb->w || y >= fb->h || cov <= 0.0) return;
    if (cov > 1.0) cov = 1.0;
    uint32_t dst = fb->px[y * fb->w + x];
    double sa = (double)((src_premul >> 24) & 0xff) / 255.0 * cov;
    if (sa <= 0.0) return;
    double sr = (double)((src_premul >> 16) & 0xff) * cov;
    double sg = (double)((src_premul >> 8) & 0xff) * cov;
    double sb = (double)(src_premul & 0xff) * cov;
    double dr = (double)((dst >> 16) & 0xff);
    double dg = (double)((dst >> 8) & 0xff);
    double db = (double)(dst & 0xff);
    double inv = 1.0 - sa;
    long r = lround(sr + dr * inv);
    long g = lround(sg + dg * inv);
    long b = lround(sb + db * inv);
    long a = lround(sa * 255.0 + ((dst >> 24) & 0xff) * inv);
    if (r > 255) r = 255; if (r < 0) r = 0;
    if (g > 255) g = 255; if (g < 0) g = 0;
    if (b > 255) b = 255; if (b < 0) b = 0;
    if (a > 255) a = 255; if (a < 0) a = 0;
    fb->px[y * fb->w + x] = ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static double sd_round_box(double px, double py, double cx, double cy,
                           double hx, double hy, double r)
{
    double qx = fabs(px - cx) - hx + r;
    double qy = fabs(py - cy) - hy + r;
    double ax = qx > 0 ? qx : 0;
    double ay = qy > 0 ? qy : 0;
    double outside = sqrt(ax * ax + ay * ay);
    double inside = (qx > qy ? qx : qy);
    if (inside > 0) inside = 0;
    return outside + inside - r;
}

static void fill_round_rect(struct fb *fb, double x0, double y0, double w, double h,
                            double radius, uint32_t color, int corners)
{
    if (w <= 0 || h <= 0) return;
    double cx = x0 + w * 0.5, cy = y0 + h * 0.5;
    double hx = w * 0.5, hy = h * 0.5;
    if (radius > hx) radius = hx;
    if (radius > hy) radius = hy;
    if (radius < 0) radius = 0;
    int ix0 = (int)floor(x0) - 1, ix1 = (int)ceil(x0 + w) + 1;
    int iy0 = (int)floor(y0) - 1, iy1 = (int)ceil(y0 + h) + 1;
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > fb->w) ix1 = fb->w;
    if (iy1 > fb->h) iy1 = fb->h;
    for (int y = iy0; y < iy1; y++) {
        for (int x = ix0; x < ix1; x++) {
            double px = (double)x + 0.5, py = (double)y + 0.5;
            int bit = py < cy ? (px < cx ? 1 : 2) : (px < cx ? 8 : 4);
            double sd = sd_round_box(px, py, cx, cy, hx, hy, corners & bit ? radius : 0);
            double cov = 0.5 - sd;
            if (cov > 0.0) fb_blend(fb, x, y, color, cov > 1.0 ? 1.0 : cov);
        }
    }
}

static void stroke_round_rect(struct fb *fb, double x0, double y0, double w, double h,
                              double radius, double border, uint32_t color, int corners)
{
    if (w <= 0 || h <= 0 || border <= 0) return;
    double cx = x0 + w * 0.5, cy = y0 + h * 0.5;
    double hx = w * 0.5, hy = h * 0.5;
    if (radius > hx) radius = hx;
    if (radius > hy) radius = hy;
    int ix0 = (int)floor(x0 - border) - 1, ix1 = (int)ceil(x0 + w + border) + 1;
    int iy0 = (int)floor(y0 - border) - 1, iy1 = (int)ceil(y0 + h + border) + 1;
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > fb->w) ix1 = fb->w;
    if (iy1 > fb->h) iy1 = fb->h;
    for (int y = iy0; y < iy1; y++) {
        for (int x = ix0; x < ix1; x++) {
            double px = (double)x + 0.5, py = (double)y + 0.5;
            int bit = py < cy ? (px < cx ? 1 : 2) : (px < cx ? 8 : 4);
            double sd = sd_round_box(px, py, cx, cy, hx, hy, corners & bit ? radius : 0);
            double sd_stroke = fabs(sd) - border * 0.5;
            double cov = 0.5 - sd_stroke;
            if (cov > 0.0) fb_blend(fb, x, y, color, cov > 1.0 ? 1.0 : cov);
        }
    }
}

static void fill_circle(struct fb *fb, double cx, double cy, double r, uint32_t color)
{
    if (r <= 0) return;
    int ix0 = (int)floor(cx - r) - 1, ix1 = (int)ceil(cx + r) + 1;
    int iy0 = (int)floor(cy - r) - 1, iy1 = (int)ceil(cy + r) + 1;
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > fb->w) ix1 = fb->w;
    if (iy1 > fb->h) iy1 = fb->h;
    for (int y = iy0; y < iy1; y++) {
        for (int x = ix0; x < ix1; x++) {
            double dx = (double)x + 0.5 - cx, dy = (double)y + 0.5 - cy;
            double sd = sqrt(dx * dx + dy * dy) - r;
            double cov = 0.5 - sd;
            if (cov > 0.0) fb_blend(fb, x, y, color, cov > 1.0 ? 1.0 : cov);
        }
    }
}

static void stroke_circle(struct fb *fb, double cx, double cy, double r,
                          double border, uint32_t color)
{
    if (r <= 0 || border <= 0) return;
    double ro = r + border * 0.5;
    int ix0 = (int)floor(cx - ro) - 1, ix1 = (int)ceil(cx + ro) + 1;
    int iy0 = (int)floor(cy - ro) - 1, iy1 = (int)ceil(cy + ro) + 1;
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > fb->w) ix1 = fb->w;
    if (iy1 > fb->h) iy1 = fb->h;
    for (int y = iy0; y < iy1; y++) {
        for (int x = ix0; x < ix1; x++) {
            double dx = (double)x + 0.5 - cx, dy = (double)y + 0.5 - cy;
            double sd = fabs(sqrt(dx * dx + dy * dy) - r) - border * 0.5;
            double cov = 0.5 - sd;
            if (cov > 0.0) fb_blend(fb, x, y, color, cov > 1.0 ? 1.0 : cov);
        }
    }
}

/* 3x5 micro font; each row uses bits 2..0 (left to right). */
static bool ascii_glyph(char c, unsigned char rows[5])
{
    static const unsigned char space[5] = {0,0,0,0,0};
    static const unsigned char plus_[5] = {0,2,7,2,0};
    static const unsigned char minus_[5] = {0,0,7,0,0};
    static const unsigned char dot_[5] = {0,0,0,0,2};
    static const unsigned char colon_[5] = {0,2,0,2,0};
    static const unsigned char slash_[5] = {1,1,2,4,4};
    static const unsigned char question_[5] = {7,1,2,0,2};
    static const unsigned char digits[10][5] = {
        {7,5,5,5,7}, {2,6,2,2,7}, {7,1,7,4,7}, {7,1,7,1,7}, {5,5,7,1,1},
        {7,4,7,1,7}, {7,4,7,5,7}, {7,1,2,2,2}, {7,5,7,5,7}, {7,5,7,1,7}
    };
    static const unsigned char letters[26][5] = {
        {2,5,7,5,5}, /* A */
        {6,5,6,5,6}, /* B */
        {3,4,4,4,3}, /* C */
        {6,5,5,5,6}, /* D */
        {7,4,6,4,7}, /* E */
        {7,4,6,4,4}, /* F */
        {3,4,5,5,3}, /* G */
        {5,5,7,5,5}, /* H */
        {7,2,2,2,7}, /* I */
        {1,1,1,5,2}, /* J */
        {5,5,6,5,5}, /* K */
        {4,4,4,4,7}, /* L */
        {5,7,5,5,5}, /* M */
        {6,5,5,5,5}, /* N */
        {2,5,5,5,2}, /* O */
        {6,5,6,4,4}, /* P */
        {2,5,5,7,3}, /* Q */
        {6,5,6,5,5}, /* R */
        {3,4,2,1,6}, /* S */
        {7,2,2,2,2}, /* T */
        {5,5,5,5,7}, /* U */
        {5,5,5,5,2}, /* V */
        {5,5,5,7,5}, /* W */
        {5,5,2,5,5}, /* X */
        {5,5,2,2,2}, /* Y */
        {7,1,2,4,7}, /* Z */
    };
    if (c == ' ') { memcpy(rows, space, 5); return true; }
    if (c == '+') { memcpy(rows, plus_, 5); return true; }
    if (c == '-') { memcpy(rows, minus_, 5); return true; }
    if (c == '.') { memcpy(rows, dot_, 5); return true; }
    if (c == ':') { memcpy(rows, colon_, 5); return true; }
    if (c == '/') { memcpy(rows, slash_, 5); return true; }
    if (c == '?') { memcpy(rows, question_, 5); return true; }
    if (c >= '0' && c <= '9') { memcpy(rows, digits[c - '0'], 5); return true; }
    if (c >= 'A' && c <= 'Z') { memcpy(rows, letters[c - 'A'], 5); return true; }
    return false;
}

/* Decode one UTF-8 codepoint; returns bytes consumed (>=1). */
static size_t utf8_next(const char *s, uint32_t *cp)
{
    const unsigned char *p = (const unsigned char *)s;
    if (p[0] < 0x80) { *cp = p[0]; return 1; }
    if ((p[0] & 0xe0) == 0xc0 && (p[1] & 0xc0) == 0x80) {
        *cp = ((uint32_t)(p[0] & 0x1f) << 6) | (p[1] & 0x3f);
        return 2;
    }
    if ((p[0] & 0xf0) == 0xe0 && (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80) {
        *cp = ((uint32_t)(p[0] & 0x0f) << 12) | ((uint32_t)(p[1] & 0x3f) << 6) | (p[2] & 0x3f);
        return 3;
    }
    if ((p[0] & 0xf8) == 0xf0 && (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80 && (p[3] & 0xc0) == 0x80) {
        *cp = ((uint32_t)(p[0] & 0x07) << 18) | ((uint32_t)(p[1] & 0x3f) << 12) |
              ((uint32_t)(p[2] & 0x3f) << 6) | (p[3] & 0x3f);
        return 4;
    }
    *cp = '?';
    return 1;
}

static void glyph_for_cp(uint32_t cp, unsigned char rows[5])
{
    /* ASCII keys are rendered uppercase. */
    if (cp < 0x80) {
        char c = (char)toupper((unsigned char)cp);
        if (ascii_glyph(c, rows)) return;
        ascii_glyph('?', rows);
        return;
    }
    /* Controller / typographic glyphs usable directly as button labels. */
    switch (cp) {
    case 0x25CB: { unsigned char r[5] = {2,5,5,5,2}; memcpy(rows, r, 5); return; } /* ○ */
    case 0x00D7:
    case 0x2715:
    case 0x2573: { unsigned char r[5] = {5,5,2,5,5}; memcpy(rows, r, 5); return; } /* × */
    case 0x25B3:
    case 0x2206: { unsigned char r[5] = {2,5,5,5,7}; memcpy(rows, r, 5); return; } /* △ */
    case 0x25A1: { unsigned char r[5] = {7,5,5,5,7}; memcpy(rows, r, 5); return; } /* □ */
    case 0x25A0: { unsigned char r[5] = {7,7,7,7,7}; memcpy(rows, r, 5); return; } /* ■ */
    case 0x2191: { unsigned char r[5] = {2,7,2,2,2}; memcpy(rows, r, 5); return; } /* ↑ */
    case 0x2193: { unsigned char r[5] = {2,2,2,7,2}; memcpy(rows, r, 5); return; } /* ↓ */
    case 0x2190: { unsigned char r[5] = {4,6,7,6,4}; memcpy(rows, r, 5); return; } /* ← */
    case 0x2192: { unsigned char r[5] = {1,3,7,3,1}; memcpy(rows, r, 5); return; } /* → */
    case 0x25C0: { unsigned char r[5] = {4,6,7,6,4}; memcpy(rows, r, 5); return; } /* ◀ */
    case 0x25B6: { unsigned char r[5] = {1,3,7,3,1}; memcpy(rows, r, 5); return; } /* ▶ */
    case 0x25B2: { unsigned char r[5] = {2,7,2,2,2}; memcpy(rows, r, 5); return; } /* ▲ */
    case 0x25BC: { unsigned char r[5] = {2,2,2,7,2}; memcpy(rows, r, 5); return; } /* ▼ */
    default: {
        unsigned char r[5] = {7,1,2,0,2};
        memcpy(rows, r, 5);
        return;
    }
    }
}

static void draw_text_bitmap(struct fb *fb, double cx, double cy, const char *text,
                             double max_w, double max_h, uint32_t color,
                             const struct t2k_control *style)
{
    if (!text || !*text || max_w <= 0 || max_h <= 0) return;
    uint32_t cps[64];
    int n = 0;
    const char *p = text;
    while (*p && n < 64) {
        uint32_t cp = 0;
        size_t used = utf8_next(p, &cp);
        cps[n++] = cp;
        p += used;
    }
    if (n == 0) return;
    int cells_w = n * 4 - 1;
    int sw = (int)(max_w / cells_w);
    int sh = (int)(max_h / 5.0);
    int scale = sw < sh ? sw : sh;
    if (scale < 1) scale = 1;
    if (scale > 12) scale = 12;
    double total_w = (double)cells_w * scale;
    double total_h = 5.0 * scale;
    int rotation = style ? style->text_rotation : 0;
    double align = style ? style->text_align * fmax(0, max_w - total_w) * 0.5 : 0;
    double x0 = floor(cx + align - total_w * 0.5);
    double y0 = floor(cy - total_h * 0.5);
    for (int i = 0; i < n; i++) {
        unsigned char rows[5];
        glyph_for_cp(cps[i], rows);
        for (int r = 0; r < 5; r++) {
            for (int c = 0; c < 3; c++) {
                if (!(rows[r] & (1u << (2 - c)))) continue;
                int bx = (int)(x0 + ((double)i * 4.0 + (double)c) * scale);
                int by = (int)(y0 + (double)r * scale);
                for (int yy = 0; yy < scale; yy++)
                    for (int xx = 0; xx < scale; xx++) {
                        int x = bx + xx, y = by + yy;
                        if (rotation) {
                            double dx = x + 0.5 - cx, dy = y + 0.5 - cy;
                            x = (int)floor(cx + (rotation == 90 ? -dy : rotation == 180 ? -dx : dy));
                            y = (int)floor(cy + (rotation == 90 ? dx : rotation == 180 ? -dy : -dx));
                        }
                        fb_blend(fb, x, y, color, 1.0);
                    }
            }
        }
    }
}

/* ---- Real text rendering via Pango/Cairo (dlopen, no extra deps) ---- */
typedef struct _cairo cairo_t;
typedef struct _cairo_surface cairo_surface_t;
typedef struct _PangoLayout PangoLayout;
typedef struct _PangoFontDescription PangoFontDescription;

static struct {
    bool tried;
    bool ok;
    void *libcairo, *libpangocairo, *libpango, *libgobject;
    cairo_surface_t *(*image_surface_create_for_data)(unsigned char *, int, int, int, int);
    cairo_t *(*create)(cairo_surface_t *);
    void (*destroy)(cairo_t *);
    void (*surface_destroy)(cairo_surface_t *);
    void (*surface_flush)(cairo_surface_t *);
    void (*surface_mark_dirty)(cairo_surface_t *);
    void (*set_source_rgba)(cairo_t *, double, double, double, double);
    void (*move_to)(cairo_t *, double, double);
    void (*save)(cairo_t *);
    void (*restore)(cairo_t *);
    void (*translate)(cairo_t *, double, double);
    void (*rotate)(cairo_t *, double);
    PangoLayout *(*pango_cairo_create_layout)(cairo_t *);
    void (*pango_cairo_show_layout)(cairo_t *, PangoLayout *);
    PangoFontDescription *(*pango_font_description_from_string)(const char *);
    void (*pango_font_description_set_absolute_size)(PangoFontDescription *, double);
    void (*pango_font_description_free)(PangoFontDescription *);
    void (*pango_layout_set_text)(PangoLayout *, const char *, int);
    void (*pango_layout_set_font_description)(PangoLayout *, const PangoFontDescription *);
    void (*pango_layout_get_pixel_size)(PangoLayout *, int *, int *);
    void (*g_object_unref)(void *);
} tp;

static cairo_t *g_cr;
static cairo_surface_t *g_cr_surface;

#define LOAD_SYM(var, lib, name) do { *(void **)(&(var)) = dlsym((lib), (name)); if (!(var)) return; } while (0)

static void text_backend_init(void)
{
    if (tp.tried) return;
    tp.tried = true;
    tp.libcairo = dlopen("libcairo.so.2", RTLD_LAZY | RTLD_LOCAL);
    tp.libpangocairo = dlopen("libpangocairo-1.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    tp.libpango = dlopen("libpango-1.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    tp.libgobject = dlopen("libgobject-2.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!tp.libcairo || !tp.libpangocairo || !tp.libpango || !tp.libgobject) goto fail;
    LOAD_SYM(tp.image_surface_create_for_data, tp.libcairo, "cairo_image_surface_create_for_data");
    LOAD_SYM(tp.create, tp.libcairo, "cairo_create");
    LOAD_SYM(tp.destroy, tp.libcairo, "cairo_destroy");
    LOAD_SYM(tp.surface_destroy, tp.libcairo, "cairo_surface_destroy");
    LOAD_SYM(tp.surface_flush, tp.libcairo, "cairo_surface_flush");
    LOAD_SYM(tp.surface_mark_dirty, tp.libcairo, "cairo_surface_mark_dirty");
    LOAD_SYM(tp.set_source_rgba, tp.libcairo, "cairo_set_source_rgba");
    LOAD_SYM(tp.move_to, tp.libcairo, "cairo_move_to");
    LOAD_SYM(tp.save, tp.libcairo, "cairo_save");
    LOAD_SYM(tp.restore, tp.libcairo, "cairo_restore");
    LOAD_SYM(tp.translate, tp.libcairo, "cairo_translate");
    LOAD_SYM(tp.rotate, tp.libcairo, "cairo_rotate");
    LOAD_SYM(tp.pango_cairo_create_layout, tp.libpangocairo, "pango_cairo_create_layout");
    LOAD_SYM(tp.pango_cairo_show_layout, tp.libpangocairo, "pango_cairo_show_layout");
    LOAD_SYM(tp.pango_font_description_from_string, tp.libpango, "pango_font_description_from_string");
    LOAD_SYM(tp.pango_font_description_set_absolute_size, tp.libpango, "pango_font_description_set_absolute_size");
    LOAD_SYM(tp.pango_font_description_free, tp.libpango, "pango_font_description_free");
    LOAD_SYM(tp.pango_layout_set_text, tp.libpango, "pango_layout_set_text");
    LOAD_SYM(tp.pango_layout_set_font_description, tp.libpango, "pango_layout_set_font_description");
    LOAD_SYM(tp.pango_layout_get_pixel_size, tp.libpango, "pango_layout_get_pixel_size");
    LOAD_SYM(tp.g_object_unref, tp.libgobject, "g_object_unref");
    tp.ok = true;
    T2K_INFO("text renderer: pango/cairo real-text backend ready (CJK via fontconfig)");
    return;
fail:
    tp.ok = false;
    T2K_INFO("text renderer: pango/cairo unavailable, using built-in ASCII/symbol bitmap fallback");
}

bool t2k_text_is_pango(void)
{
    text_backend_init();
    return tp.ok;
}

static void draw_text_pango(cairo_t *cr, double cx, double cy, const char *text,
                            double max_w, double max_h, uint32_t color,
                            const struct t2k_control *style)
{
    double a = (double)((color >> 24) & 0xff) / 255.0;
    if (a <= 0.0) return;
    double r = (double)((color >> 16) & 0xff) / 255.0 / a;
    double g = (double)((color >> 8) & 0xff) / 255.0 / a;
    double b = (double)(color & 0xff) / 255.0 / a;
    if (r > 1) r = 1;
    if (g > 1) g = 1;
    if (b > 1) b = 1;
    PangoLayout *layout = tp.pango_cairo_create_layout(cr);
    if (!layout) return;
    bool bold = !style || style->bold;
    const char *font = style && style->italic
        ? (bold ? "Sans Bold Italic" : "Sans Italic") : (bold ? "Sans Bold" : "Sans");
    PangoFontDescription *desc = tp.pango_font_description_from_string(font);
    if (!desc) { tp.g_object_unref(layout); return; }
    tp.pango_layout_set_text(layout, text, -1);
    /* measure at a reference size, then scale to fit the control box */
    double base_px = 64.0;
    tp.pango_font_description_set_absolute_size(desc, base_px * 1024.0);
    tp.pango_layout_set_font_description(layout, desc);
    int w = 0, h = 0;
    tp.pango_layout_get_pixel_size(layout, &w, &h);
    if (w <= 0 || h <= 0) {
        tp.pango_font_description_free(desc);
        tp.g_object_unref(layout);
        return;
    }
    double scale = max_w / (double)w;
    double sy = max_h / (double)h;
    if (sy < scale) scale = sy;
    double px = base_px * scale;
    if (px < 4.0) px = 4.0;
    if (px > 4096.0) px = 4096.0;
    tp.pango_font_description_set_absolute_size(desc, px * 1024.0);
    tp.pango_layout_set_font_description(layout, desc);
    tp.pango_layout_get_pixel_size(layout, &w, &h);
    if (style) cx += style->text_align * fmax(0, max_w - w) * 0.5;
    double x = floor(cx - (double)w * 0.5);
    double y = floor(cy - (double)h * 0.5);
    tp.set_source_rgba(cr, r, g, b, a);
    tp.move_to(cr, x, y);
    tp.pango_cairo_show_layout(cr, layout);
    tp.pango_font_description_free(desc);
    tp.g_object_unref(layout);
}

static void draw_text(struct fb *fb, double cx, double cy, const char *text,
                      double max_w, double max_h, uint32_t color)
{
    if (!text || !*text || max_w <= 0 || max_h <= 0) return;
    if (g_cr) {
        draw_text_pango(g_cr, cx, cy, text, max_w, max_h, color, NULL);
        return;
    }
    draw_text_bitmap(fb, cx, cy, text, max_w, max_h, color, NULL);
}

/* Keep the glyph opaque in both states. Only the plate and rim light up. */
static void draw_button(struct fb *fb, const struct t2k_snap_ctl *sc)
{
    const struct t2k_control *c = sc->cfg;
    bool pressed = sc->press_count > 0;
    uint32_t text = col_rgba(255, 255, 255, 1.0);
    uint32_t fill = pressed ? col_rgba(255, 255, 255, 0.34)
                            : col_rgba(64, 64, 64, 0.48);
    uint32_t rim = pressed ? col_rgba(255, 255, 255, 0.95)
                           : col_rgba(192, 192, 192, 0.38);
    int corners = c->has_corners ? c->corners : 15;
    double radius = fmin(sc->rh * 0.22, sc->rw * 0.35);
    fill_round_rect(fb, sc->rx, sc->ry, sc->rw, sc->rh, radius, fill, corners);
    stroke_round_rect(fb, sc->rx, sc->ry, sc->rw, sc->rh, radius, 2.0, rim, corners);
    double cx = sc->rx + sc->rw * 0.5, cy = sc->ry + sc->rh * 0.5;
    bool vertical = c->text_rotation == 90 || c->text_rotation == 270;
    double tw = (vertical ? sc->rh : sc->rw) * 0.92;
    double th = (vertical ? sc->rw : sc->rh) * 0.82;
    if (!g_cr) {
        draw_text_bitmap(fb, cx, cy, c->label, tw, th, text, c);
    } else if (c->text_rotation) {
        tp.save(g_cr);
        tp.translate(g_cr, cx, cy);
        tp.rotate(g_cr, c->text_rotation * (acos(-1.0) / 180.0));
        draw_text_pango(g_cr, 0, 0, c->label, tw, th, text, c);
        tp.restore(g_cr);
    } else {
        draw_text_pango(g_cr, cx, cy, c->label, tw, th, text, c);
    }
}

static void draw_joystick_base(struct fb *fb, const struct t2k_snap_ctl *sc)
{
    double cx = sc->rx + sc->rw * 0.5;
    double cy = sc->ry + sc->rh * 0.5;
    double radius = (sc->rw < sc->rh ? sc->rw : sc->rh) * 0.5;
    if (radius <= 1) return;
    /* The base belongs to the layout. Relative travel is measured from
     * touch-down so an off-centre press alone never steers the game. */
    fill_circle(fb, cx, cy, radius, col_rgba(64, 64, 64, 0.40));
    stroke_circle(fb, cx, cy, radius, 2.5, col_rgba(180, 180, 180, 0.78));
}

static void draw_joystick_knob(struct fb *fb, const struct t2k_snap_ctl *sc)
{
    double cx = sc->rx + sc->rw * 0.5;
    double cy = sc->ry + sc->rh * 0.5;
    double radius = (sc->rw < sc->rh ? sc->rw : sc->rh) * 0.5;
    if (radius <= 1) return;
    double kr = radius * 0.40;
    double travel = (radius - kr) / radius;
    double kx = cx + sc->knob_dx * travel;
    double ky = cy + sc->knob_dy * travel;
    fill_circle(fb, kx, ky, kr, col_rgba(255, 255, 255, sc->joy_active ? 1.0 : 0.82));
    stroke_circle(fb, kx, ky, kr, 2.0, col_rgba(255, 255, 255, 1.0));
}

/* D-pad controls use plain direction characters. A single-direction dpad
 * control renders its custom label; a full dpad module renders four arrows. */
static void draw_dpad(struct fb *fb, const struct t2k_snap_ctl *sc)
{
    const struct t2k_control *c = sc->cfg;
    if (c->action.kind == ACT_HAT_DIR) {
        draw_button(fb, sc);
        return;
    }
    double cx = sc->rx + sc->rw * 0.5;
    double cy = sc->ry + sc->rh * 0.5;
    double radius = (sc->rw < sc->rh ? sc->rw : sc->rh) * 0.5;
    if (radius <= 1) return;
    const char *arrows[3][3] = {{NULL, "▲", NULL}, {"◀", NULL, "▶"}, {NULL, "▼", NULL}};
    double w = sc->rw / 3, h = sc->rh / 3;
    double gap = fmax(1, radius * 0.022);
    for (int row = 0; row < 3; row++) {
        for (int col = 0; col < 3; col++) {
            int dx = col - 1, dy = row - 1;
            double x = cx + dx * w, y = cy + dy * h;
            bool hot = (dx || dy) && dx == sc->dir_x && dy == sc->dir_y;
            uint32_t fill = hot ? col_rgba(255, 255, 255, 0.35) : col_rgba(64, 64, 64, 0.48);
            static const int masks[3][3] = {{1, 0, 2}, {0, 0, 0}, {8, 0, 4}};
            int corners = masks[row][col] & (c->has_corners ? c->corners : 15);
            fill_round_rect(fb, x - (w-gap)/2, y - (h-gap)/2, w-gap, h-gap,
                            radius * 0.28, fill, corners);
            stroke_round_rect(fb, x - (w-gap)/2, y - (h-gap)/2, w-gap, h-gap,
                              radius * 0.28, 1, col_rgba(192, 192, 192, 0.38), corners);
            if (arrows[row][col])
                draw_text(fb, x, y, arrows[row][col], radius * 0.47, radius * 0.42,
                          col_rgba(255, 255, 255, 1));
        }
    }
}

static void draw_touchpad(struct fb *fb, const struct t2k_snap_ctl *sc)
{
    uint32_t fill = sc->tp_count > 0 ? col_rgba(255, 255, 255, 0.30) : col_rgba(64, 64, 64, 0.40);
    uint32_t border = sc->tp_count > 0 ? col_rgba(255, 255, 255, 0.95) : col_rgba(192, 192, 192, 0.38);
    fill_round_rect(fb, sc->rx, sc->ry, sc->rw, sc->rh, sc->rh * 0.14, fill, 15);
    stroke_round_rect(fb, sc->rx, sc->ry, sc->rw, sc->rh, sc->rh * 0.14, 2.0, border, 15);
    draw_text(fb, sc->rx + sc->rw * 0.5, sc->ry + sc->rh * 0.5,
              sc->cfg->label, sc->rw * 0.68, sc->rh * 0.38, col_rgba(255, 255, 255, 1.0));
}

#define CTL_CACHE_MAX 256

struct ctl_cache {
    bool valid;
    bool joystick_base;
    const struct t2k_control *cfg;
    int w, h, x0, y0, cw, ch;
    uint32_t *px;
    double rx, ry, rw, rh;
    int type, action_kind, corners;
    bool has_corners, bold, italic;
    int text_align, text_rotation;
    int press, tp, dir_x, dir_y;
    char label[96];
};

static struct ctl_cache g_ctl_cache[CTL_CACHE_MAX];
static unsigned int g_ctl_cache_evict;

static bool cache_is_joystick_base(const struct t2k_snap_ctl *sc)
{
    return sc->cfg->type == CTL_JOYSTICK;
}

static struct ctl_cache *cache_entry(const struct t2k_control *cfg)
{
    struct ctl_cache *empty = NULL;
    for (int i = 0; i < CTL_CACHE_MAX; i++) {
        struct ctl_cache *e = &g_ctl_cache[i];
        if (e->valid && e->cfg == cfg) return e;
        if (!e->valid && !empty) empty = e;
    }
    if (!empty) {
        empty = &g_ctl_cache[g_ctl_cache_evict++ % CTL_CACHE_MAX];
        free(empty->px);
        memset(empty, 0, sizeof(*empty));
    }
    return empty;
}

static bool cache_matches(const struct ctl_cache *e,
                          const struct t2k_snap_ctl *sc,
                          int w, int h, bool joystick_base)
{
    const struct t2k_control *c = sc->cfg;
    if (!e->valid || e->w != w || e->h != h ||
        e->joystick_base != joystick_base ||
        e->rx != sc->rx || e->ry != sc->ry ||
        e->rw != sc->rw || e->rh != sc->rh)
        return false;
    if (joystick_base) return true;
    int press = sc->press_count > 0 ? 1 : 0;
    int tp = sc->tp_count > 0 ? 1 : 0;
    if (e->type != (int)c->type ||
        e->action_kind != (int)c->action.kind ||
        e->corners != c->corners ||
        e->has_corners != c->has_corners ||
        e->bold != c->bold || e->italic != c->italic ||
        e->text_align != c->text_align ||
        e->text_rotation != c->text_rotation ||
        e->press != press || e->tp != tp ||
        e->dir_x != sc->dir_x || e->dir_y != sc->dir_y ||
        strncmp(e->label, c->label, sizeof(e->label)) != 0)
        return false;
    return true;
}

static void cache_cairo_begin(uint32_t *pixels, int w, int h)
{
    g_cr = NULL;
    g_cr_surface = NULL;
    if (!tp.ok) return;
    g_cr_surface = tp.image_surface_create_for_data((unsigned char *)pixels, 0, w, h, w * 4);
    if (g_cr_surface) {
        tp.surface_mark_dirty(g_cr_surface);
        g_cr = tp.create(g_cr_surface);
    }
}

static void cache_cairo_end(void)
{
    if (g_cr_surface) tp.surface_flush(g_cr_surface);
    if (g_cr) tp.destroy(g_cr);
    if (g_cr_surface) tp.surface_destroy(g_cr_surface);
    g_cr = NULL;
    g_cr_surface = NULL;
}

static void draw_cached_control(struct fb *fb, const struct t2k_snap_ctl *sc)
{
    switch (sc->cfg->type) {
    case CTL_BUTTON:
    case CTL_LAYER_SWITCH:
        draw_button(fb, sc);
        break;
    case CTL_JOYSTICK:
        if (cache_is_joystick_base(sc))
            draw_joystick_base(fb, sc);
        else
            draw_dpad(fb, sc);
        break;
    case CTL_DPAD:
        draw_dpad(fb, sc);
        break;
    case CTL_TOUCHPAD:
        draw_touchpad(fb, sc);
        break;
    }
}

static void blit_cache(struct fb *fb, const struct ctl_cache *e)
{
    for (int y = 0; y < e->ch; y++) {
        const uint32_t *src = e->px + (size_t)y * (size_t)e->cw;
        uint32_t *dst = fb->px + (size_t)(e->y0 + y) * (size_t)fb->w + (size_t)e->x0;
        for (int x = 0; x < e->cw; x++) {
            uint32_t s = src[x];
            if (!s) continue;
            if (!dst[x]) dst[x] = s;
            else fb_blend(fb, e->x0 + x, e->y0 + y, s, 1.0);
        }
    }
}

static void render_control_cached(struct fb *fb, const struct t2k_snap_ctl *sc)
{
    int w = fb->w, h = fb->h;
    bool joystick_base = cache_is_joystick_base(sc);
    struct ctl_cache *e = cache_entry(sc->cfg);
    if (!cache_matches(e, sc, w, h, joystick_base)) {
        int x0 = (int)floor(sc->rx) - 4;
        int y0 = (int)floor(sc->ry) - 4;
        int x1 = (int)ceil(sc->rx + sc->rw) + 4;
        int y1 = (int)ceil(sc->ry + sc->rh) + 4;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > w) x1 = w;
        if (y1 > h) y1 = h;
        int cw = x1 - x0, ch = y1 - y0;
        if (cw <= 0 || ch <= 0) return;
        if (!e->px || e->cw != cw || e->ch != ch) {
            free(e->px);
            e->px = calloc((size_t)cw * (size_t)ch, sizeof(uint32_t));
            if (!e->px) {
                memset(e, 0, sizeof(*e));
                return;
            }
        } else {
            memset(e->px, 0, (size_t)cw * (size_t)ch * sizeof(uint32_t));
        }
        struct t2k_snap_ctl local = *sc;
        local.rx -= x0;
        local.ry -= y0;
        struct fb cfb = { .px = e->px, .w = cw, .h = ch };
        if (!joystick_base) cache_cairo_begin(e->px, cw, ch);
        else { g_cr = NULL; g_cr_surface = NULL; }
        draw_cached_control(&cfb, &local);
        if (!joystick_base) cache_cairo_end();
        e->valid = true;
        e->joystick_base = joystick_base;
        e->cfg = sc->cfg;
        e->w = w;
        e->h = h;
        e->x0 = x0;
        e->y0 = y0;
        e->cw = cw;
        e->ch = ch;
        e->rx = sc->rx;
        e->ry = sc->ry;
        e->rw = sc->rw;
        e->rh = sc->rh;
        const struct t2k_control *c = sc->cfg;
        e->type = (int)c->type;
        e->action_kind = (int)c->action.kind;
        e->corners = c->corners;
        e->has_corners = c->has_corners;
        e->bold = c->bold;
        e->italic = c->italic;
        e->text_align = c->text_align;
        e->text_rotation = c->text_rotation;
        e->press = sc->press_count > 0 ? 1 : 0;
        e->tp = sc->tp_count > 0 ? 1 : 0;
        e->dir_x = sc->dir_x;
        e->dir_y = sc->dir_y;
        snprintf(e->label, sizeof(e->label), "%s", c->label);
    }
    blit_cache(fb, e);
    if (joystick_base) draw_joystick_knob(fb, sc);
}

struct render_rect {
    int x0, y0, x1, y1;
    bool valid;
};

static bool control_visible_in_snap(const struct t2k_snap *snap,
                                    const struct t2k_snap_ctl *sc)
{
    if (!sc->cfg || sc->layer_idx < 0 || sc->layer_idx >= snap->n_layers)
        return false;
    bool fixed_gui = !strcmp(sc->cfg->action_name, "toggle_gui");
    return snap->layer_visible[sc->layer_idx] ||
           (snap->controls_hidden && fixed_gui);
}

static bool control_bounds(const struct t2k_snap_ctl *sc, int w, int h,
                           struct render_rect *r)
{
    int x0 = (int)floor(sc->rx) - 4;
    int y0 = (int)floor(sc->ry) - 4;
    int x1 = (int)ceil(sc->rx + sc->rw) + 4;
    int y1 = (int)ceil(sc->ry + sc->rh) + 4;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    if (x1 <= x0 || y1 <= y0) return false;
    *r = (struct render_rect){ x0, y0, x1, y1, true };
    return true;
}

static bool menu_bounds(const struct t2k_snap_ctl *m, int w, int h,
                        struct render_rect *r)
{
    if (!m->cfg || m->rw <= 0 || m->rh <= 0) return false;
    return control_bounds(m, w, h, r);
}

static void rect_union(struct render_rect *dst, const struct render_rect *src)
{
    if (!src->valid) return;
    if (!dst->valid) {
        *dst = *src;
        return;
    }
    if (src->x0 < dst->x0) dst->x0 = src->x0;
    if (src->y0 < dst->y0) dst->y0 = src->y0;
    if (src->x1 > dst->x1) dst->x1 = src->x1;
    if (src->y1 > dst->y1) dst->y1 = src->y1;
}

static bool rect_intersects(const struct render_rect *a,
                            const struct render_rect *b)
{
    return a->valid && b->valid &&
           a->x0 < b->x1 && b->x0 < a->x1 &&
           a->y0 < b->y1 && b->y0 < a->y1;
}

static bool ctl_same_visual(const struct t2k_snap_ctl *a,
                            const struct t2k_snap_ctl *b)
{
    if (!a->cfg || !b->cfg) return a->cfg == b->cfg;
    if (a->rx != b->rx || a->ry != b->ry || a->rw != b->rw || a->rh != b->rh)
        return false;
    const struct t2k_control *ca = a->cfg, *cb = b->cfg;
    if (ca->type != cb->type || ca->action.kind != cb->action.kind ||
        ca->corners != cb->corners || ca->has_corners != cb->has_corners ||
        ca->bold != cb->bold || ca->italic != cb->italic ||
        ca->text_align != cb->text_align ||
        ca->text_rotation != cb->text_rotation ||
        strcmp(ca->label, cb->label) != 0)
        return false;
    if (ca->type == CTL_JOYSTICK)
        return a->knob_dx == b->knob_dx && a->knob_dy == b->knob_dy &&
               a->joy_active == b->joy_active;
    return (a->press_count > 0) == (b->press_count > 0) &&
           (a->tp_count > 0) == (b->tp_count > 0) &&
           a->dir_x == b->dir_x && a->dir_y == b->dir_y;
}

static bool snap_requires_full(const struct t2k_snap *a,
                               const struct t2k_snap *b, int w, int h)
{
    if (!a || a->w != b->w || a->h != b->h || b->w != w || b->h != h ||
        a->orient_idx != b->orient_idx || a->n_layers != b->n_layers ||
        a->controls_hidden != b->controls_hidden)
        return true;
    for (int li = 0; li < b->n_layers; li++)
        if (a->layer_visible[li] != b->layer_visible[li]) return true;
    return false;
}

static const struct t2k_snap_ctl *find_snap_ctl(const struct t2k_snap *snap,
                                                const struct t2k_control *cfg)
{
    if (!snap || !cfg) return NULL;
    for (int i = 0; i < snap->n_controls; i++)
        if (snap->ctls[i].cfg == cfg) return &snap->ctls[i];
    return NULL;
}

static void draw_menu(struct fb *fb, const struct t2k_snap_ctl *m)
{
    if (!m->cfg || m->rw <= 0 || m->rh <= 0) return;
    double size = fmin(m->rw, m->rh);
    double x = m->rx + m->rw * .5, y = m->ry + m->rh * .5;
    double bar = fmax(2, size * .046);
    double radius = fmin(m->rh * .22, m->rw * .35);
    uint32_t white = col_rgba(255, 255, 255, .98);
    fill_round_rect(fb, m->rx, m->ry, m->rw, m->rh, radius,
                    col_rgba(48, 48, 48, .69), 15);
    stroke_round_rect(fb, m->rx, m->ry, m->rw, m->rh, radius,
                      fmax(1, size * .018), col_rgba(255, 255, 255, .44), 15);
    for (int j = -1; j <= 1; j++)
        fill_round_rect(fb, x - size * .20, y + j * size * .125 - bar * .5,
                        size * .40, bar, bar * .5, white, 15);
}

void t2k_render_frame(const struct t2k_snap *snap, uint32_t *pixels, int w, int h)
{
    if (!snap || !pixels || w <= 0 || h <= 0) return;
    memset(pixels, 0, (size_t)w * (size_t)h * 4);
    t2k_render_frame_on_clear_buffer(snap, pixels, w, h);
}

void t2k_render_frame_on_clear_buffer(const struct t2k_snap *snap, uint32_t *pixels, int w, int h)
{
    if (!snap || !pixels || w <= 0 || h <= 0) return;
    text_backend_init();
    g_cr = NULL;
    g_cr_surface = NULL;
    struct fb fb = { .px = pixels, .w = w, .h = h };
    for (int i = 0; i < snap->n_controls; i++) {
        const struct t2k_snap_ctl *sc = &snap->ctls[i];
        if (!control_visible_in_snap(snap, sc)) continue;
        render_control_cached(&fb, sc);
    }
    /* Draw after every layout control, without a font or a translated label. */
    draw_menu(&fb, &snap->menu);
}

bool t2k_render_frame_delta(const struct t2k_snap *prev,
                            const struct t2k_snap *cur,
                            uint32_t *pixels, int w, int h,
                            int *dx, int *dy, int *dw, int *dh)
{
    if (!cur || !pixels || w <= 0 || h <= 0) return false;
    if (dx) *dx = 0;
    if (dy) *dy = 0;
    if (dw) *dw = 0;
    if (dh) *dh = 0;
    if (snap_requires_full(prev, cur, w, h)) {
        memset(pixels, 0, (size_t)w * (size_t)h * 4);
        t2k_render_frame_on_clear_buffer(cur, pixels, w, h);
        if (dx) *dx = 0;
        if (dy) *dy = 0;
        if (dw) *dw = w;
        if (dh) *dh = h;
        return true;
    }
    struct render_rect dirty = {0};
    for (int i = 0; i < cur->n_controls; i++) {
        const struct t2k_snap_ctl *b = &cur->ctls[i];
        const struct t2k_snap_ctl *a = find_snap_ctl(prev, b->cfg);
        if (a && ctl_same_visual(a, b)) continue;
        struct render_rect ra, rb;
        if (a && control_bounds(a, w, h, &ra)) rect_union(&dirty, &ra);
        if (control_bounds(b, w, h, &rb)) rect_union(&dirty, &rb);
    }
    for (int i = 0; i < prev->n_controls; i++) {
        const struct t2k_snap_ctl *a = &prev->ctls[i];
        if (find_snap_ctl(cur, a->cfg)) continue;
        struct render_rect ra;
        if (control_bounds(a, w, h, &ra)) rect_union(&dirty, &ra);
    }
    {
        struct render_rect ra, rb;
        bool ha = menu_bounds(&prev->menu, w, h, &ra);
        bool hb = menu_bounds(&cur->menu, w, h, &rb);
        if (ha != hb ||
            (ha && (prev->menu.rx != cur->menu.rx ||
                    prev->menu.ry != cur->menu.ry ||
                    prev->menu.rw != cur->menu.rw ||
                    prev->menu.rh != cur->menu.rh))) {
            if (ha) rect_union(&dirty, &ra);
            if (hb) rect_union(&dirty, &rb);
        }
    }
    if (!dirty.valid) return false;
    /* Every control intersecting the dirty rectangle must be fully redrawn
     * because control caches contain alpha and blend once over a cleared
     * background. Grow the rectangle until it covers all such controls. */
    for (;;) {
        struct render_rect before = dirty;
        for (int i = 0; i < cur->n_controls; i++) {
            const struct t2k_snap_ctl *sc = &cur->ctls[i];
            if (!control_visible_in_snap(cur, sc)) continue;
            struct render_rect r;
            if (!control_bounds(sc, w, h, &r) || !rect_intersects(&r, &dirty))
                continue;
            rect_union(&dirty, &r);
        }
        struct render_rect mr;
        if (menu_bounds(&cur->menu, w, h, &mr) &&
            rect_intersects(&mr, &dirty))
            rect_union(&dirty, &mr);
        if (dirty.x0 == before.x0 && dirty.y0 == before.y0 &&
            dirty.x1 == before.x1 && dirty.y1 == before.y1)
            break;
    }
    text_backend_init();
    g_cr = NULL;
    g_cr_surface = NULL;
    struct fb fb = { .px = pixels, .w = w, .h = h };
    for (int y = dirty.y0; y < dirty.y1; y++) {
        uint32_t *row = pixels + (size_t)y * (size_t)w + (size_t)dirty.x0;
        memset(row, 0, (size_t)(dirty.x1 - dirty.x0) * sizeof(uint32_t));
    }
    for (int i = 0; i < cur->n_controls; i++) {
        const struct t2k_snap_ctl *sc = &cur->ctls[i];
        if (!control_visible_in_snap(cur, sc)) continue;
        struct render_rect r;
        if (!control_bounds(sc, w, h, &r) || !rect_intersects(&r, &dirty))
            continue;
        render_control_cached(&fb, sc);
    }
    struct render_rect mr;
    if (menu_bounds(&cur->menu, w, h, &mr) && rect_intersects(&mr, &dirty))
        draw_menu(&fb, &cur->menu);
    if (dx) *dx = dirty.x0;
    if (dy) *dy = dirty.y0;
    if (dw) *dw = dirty.x1 - dirty.x0;
    if (dh) *dh = dirty.y1 - dirty.y0;
    return true;
}
