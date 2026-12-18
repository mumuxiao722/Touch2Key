/* SPDX-License-Identifier: GPL-3.0-only */
#include "render.h"
#include "util.h"
#include <ctype.h>
#include <dlfcn.h>
#include <math.h>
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
                            double radius, uint32_t color)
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
            double sd = sd_round_box(px, py, cx, cy, hx, hy, radius);
            double cov = 0.5 - sd;
            if (cov > 0.0) fb_blend(fb, x, y, color, cov > 1.0 ? 1.0 : cov);
        }
    }
}

static void stroke_round_rect(struct fb *fb, double x0, double y0, double w, double h,
                              double radius, double border, uint32_t color)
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
            double sd = sd_round_box(px, py, cx, cy, hx, hy, radius);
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
                             double max_w, double max_h, uint32_t color)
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
    double x0 = floor(cx - total_w * 0.5);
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
                    for (int xx = 0; xx < scale; xx++)
                        fb_blend(fb, bx + xx, by + yy, color, 1.0);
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
                            double max_w, double max_h, uint32_t color)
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
    PangoFontDescription *desc = tp.pango_font_description_from_string("Sans Bold");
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
        draw_text_pango(g_cr, cx, cy, text, max_w, max_h, color);
        return;
    }
    draw_text_bitmap(fb, cx, cy, text, max_w, max_h, color);
}

/* Buttons are rendered directly as their (customizable) character labels,
 * with no background box/border, per 2026-12-18 design feedback. */
static void draw_button(struct fb *fb, const struct t2k_snap_ctl *sc)
{
    const struct t2k_control *c = sc->cfg;
    bool pressed = sc->press_count > 0;
    bool active = sc->active_count > 0;
    uint32_t text;
    if (c->type == CTL_LAYER_SWITCH) {
        text = pressed ? col_rgba(255, 220, 120, 1.0)
                       : (active ? col_rgba(255, 210, 110, 0.95) : col_rgba(255, 196, 90, 0.80));
    } else if (c->action.kind == ACT_EXIT) {
        text = pressed ? col_rgba(255, 120, 120, 1.0) : col_rgba(255, 150, 150, 0.85);
    } else {
        text = pressed ? col_rgba(255, 255, 255, 1.0)
                       : (active ? col_rgba(160, 230, 255, 0.95) : col_rgba(245, 248, 255, 0.86));
    }
    if (pressed) {
        /* Button press feedback: glow/light-up panel only while pressed;
         * idle controls remain plain text without any box. */
        uint32_t glow_fill, glow_border;
        if (c->type == CTL_LAYER_SWITCH) {
            glow_fill = col_rgba(255, 176, 32, 0.34);
            glow_border = col_rgba(255, 220, 120, 0.92);
        } else if (c->action.kind == ACT_EXIT) {
            glow_fill = col_rgba(232, 64, 64, 0.38);
            glow_border = col_rgba(255, 140, 140, 0.92);
        } else {
            glow_fill = col_rgba(40, 190, 255, 0.34);
            glow_border = col_rgba(130, 225, 255, 0.95);
        }
        double radius = sc->rh * 0.22;
        if (radius > sc->rw * 0.35) radius = sc->rw * 0.35;
        fill_round_rect(fb, sc->rx, sc->ry, sc->rw, sc->rh, radius, glow_fill);
        stroke_round_rect(fb, sc->rx, sc->ry, sc->rw, sc->rh, radius, 2.0, glow_border);
    }
    draw_text(fb, sc->rx + sc->rw * 0.5, sc->ry + sc->rh * 0.5,
              c->label, sc->rw * 0.92, sc->rh * 0.82, text);
}

static void draw_joystick(struct fb *fb, const struct t2k_snap_ctl *sc)
{
    double cx = sc->rx + sc->rw * 0.5;
    double cy = sc->ry + sc->rh * 0.5;
    double radius = (sc->rw < sc->rh ? sc->rw : sc->rh) * 0.5;
    if (radius <= 1) return;
    /* Floating joystick: body follows the touch-down origin (confirmed good). */
    double base_x = cx, base_y = cy;
    if (sc->joy_active) {
        base_x = sc->base_nx * fb->w;
        base_y = sc->base_ny * fb->h;
    }
    uint32_t fill = sc->joy_active ? col_rgba(16, 32, 44, 0.42) : col_rgba(14, 20, 30, 0.30);
    uint32_t border = sc->joy_active ? col_rgba(70, 200, 255, 0.92) : col_rgba(230, 238, 250, 0.45);
    fill_circle(fb, base_x, base_y, radius, fill);
    stroke_circle(fb, base_x, base_y, radius, 2.5, border);
    double kx = base_x + sc->knob_dx;
    double ky = base_y + sc->knob_dy;
    double kr = radius * 0.40;
    fill_circle(fb, kx, ky, kr, sc->joy_active ? col_rgba(40, 190, 255, 0.80) : col_rgba(150, 170, 195, 0.60));
    stroke_circle(fb, kx, ky, kr, 2.0, col_rgba(255, 255, 255, 0.7));
}

/* D-pad controls use plain direction characters. A single-direction dpad
 * control renders its custom label; a full dpad module renders four arrows. */
static void draw_dpad(struct fb *fb, const struct t2k_snap_ctl *sc)
{
    const struct t2k_control *c = sc->cfg;
    if (c->action.kind == ACT_HAT_DIR) {
        bool pressed = sc->press_count > 0;
        bool active = sc->active_count > 0;
        uint32_t col = pressed ? col_rgba(70, 210, 255, 1.0)
                               : (active ? col_rgba(160, 230, 255, 0.95) : col_rgba(245, 248, 255, 0.86));
        draw_text(fb, sc->rx + sc->rw * 0.5, sc->ry + sc->rh * 0.5,
                  c->label, sc->rw * 0.92, sc->rh * 0.82, col);
        return;
    }
    double cx = sc->rx + sc->rw * 0.5;
    double cy = sc->ry + sc->rh * 0.5;
    double radius = (sc->rw < sc->rh ? sc->rw : sc->rh) * 0.5;
    if (radius <= 1) return;
    double off = radius * 0.58;
    uint32_t base_col = sc->dpad_active ? col_rgba(245, 248, 255, 0.72) : col_rgba(245, 248, 255, 0.58);
    uint32_t hot_col = col_rgba(70, 210, 255, 1.0);
    double glyph_scale = radius * 0.50;
    if (glyph_scale < 10) glyph_scale = radius * 1.1;
    draw_text(fb, cx, cy - off, "\xE2\x86\x91", glyph_scale * 1.6, glyph_scale,
              sc->dir_y < 0 ? hot_col : base_col);
    draw_text(fb, cx + off, cy, "\xE2\x86\x92", glyph_scale * 1.6, glyph_scale,
              sc->dir_x > 0 ? hot_col : base_col);
    draw_text(fb, cx, cy + off, "\xE2\x86\x93", glyph_scale * 1.6, glyph_scale,
              sc->dir_y > 0 ? hot_col : base_col);
    draw_text(fb, cx - off, cy, "\xE2\x86\x90", glyph_scale * 1.6, glyph_scale,
              sc->dir_x < 0 ? hot_col : base_col);
}

static void draw_touchpad(struct fb *fb, const struct t2k_snap_ctl *sc)
{
    uint32_t fill = sc->tp_count > 0 ? col_rgba(20, 42, 58, 0.34) : col_rgba(14, 20, 30, 0.22);
    uint32_t border = sc->tp_count > 0 ? col_rgba(70, 200, 255, 0.85) : col_rgba(230, 238, 250, 0.38);
    fill_round_rect(fb, sc->rx, sc->ry, sc->rw, sc->rh, sc->rh * 0.14, fill);
    stroke_round_rect(fb, sc->rx, sc->ry, sc->rw, sc->rh, sc->rh * 0.14, 2.0, border);
    draw_text(fb, sc->rx + sc->rw * 0.5, sc->ry + sc->rh * 0.5,
              sc->cfg->label, sc->rw * 0.68, sc->rh * 0.38, col_rgba(255, 255, 255, 0.72));
}

void t2k_render_frame(const struct t2k_snap *snap, uint32_t *pixels, int w, int h)
{
    if (!snap || !pixels || w <= 0 || h <= 0) return;
    memset(pixels, 0, (size_t)w * (size_t)h * 4);
    text_backend_init();
    g_cr = NULL;
    g_cr_surface = NULL;
    if (tp.ok) {
        g_cr_surface = tp.image_surface_create_for_data((unsigned char *)pixels, 0, w, h, w * 4);
        if (g_cr_surface) {
            tp.surface_mark_dirty(g_cr_surface);
            g_cr = tp.create(g_cr_surface);
        }
    }
    struct fb fb = { .px = pixels, .w = w, .h = h };
    if (snap->n_controls <= 0) goto done;
    for (int i = 0; i < snap->n_controls; i++) {
        const struct t2k_snap_ctl *sc = &snap->ctls[i];
        if (sc->layer_idx < 0 || sc->layer_idx >= snap->n_layers) continue;
        if (!snap->layer_visible[sc->layer_idx]) continue;
        switch (sc->cfg->type) {
        case CTL_BUTTON:
        case CTL_LAYER_SWITCH:
            draw_button(&fb, sc);
            break;
        case CTL_JOYSTICK:
            draw_joystick(&fb, sc);
            break;
        case CTL_DPAD:
            draw_dpad(&fb, sc);
            break;
        case CTL_TOUCHPAD:
            draw_touchpad(&fb, sc);
            break;
        }
    }
done:
    if (g_cr_surface) tp.surface_flush(g_cr_surface);
    if (g_cr) tp.destroy(g_cr);
    if (g_cr_surface) tp.surface_destroy(g_cr_surface);
    g_cr = NULL;
    g_cr_surface = NULL;
}
