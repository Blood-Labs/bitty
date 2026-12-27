// Bitty's Xft text surface: draws premultiplied ARGB rectangles and UTF-8
// glyph runs into the X11 window created by native/x11.c.
//
// The renderer owns a second X display connection so the window card's handle
// stays opaque. Rectangles use PictOpSrc (exact replacement, including alpha)
// so a dirty row can be erased back to the window's translucent background
// before glyphs are composited with PictOpOver.
//
// Later cards may grow this into a shaped/cached glyph renderer; it currently
// draws one cell run per call with the core Xft API only.

#define _DEFAULT_SOURCE

#include "render.h"

#include <X11/Xft/Xft.h>
#include <fontconfig/fontconfig.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BITTY_RENDER_COLOR_CACHE 64u
#define BITTY_RENDER_FALLBACK 16u
#define BITTY_RENDER_MISSING 256u

typedef struct BittyColor {
    uint32_t argb;
    int used;
    XftColor color;
} BittyColor;

typedef struct BittyRender {
    Display *dpy;
    Window win;
    Visual *visual;
    Colormap colormap;
    int screen;
    int depth;
    XftDraw *draw;
    XftFont *font;
    /* Lazily opened per-glyph fallbacks. Emoji keep colour bitmaps; the other
       slots are per-cell-width system faces chosen by charset. */
    XftFont *emoji;
    /* Bold (bit 0) and italic (bit 1) faces of the configured family, opened
       lazily. Slot 0 stays empty because `font` is the regular face. */
    XftFont *faces[4];
    XftFont *fallback[BITTY_RENDER_FALLBACK];
    uint32_t fallback_cells[BITTY_RENDER_FALLBACK];
    uint32_t fallback_len;
    uint32_t missing[BITTY_RENDER_MISSING];
    Picture dest;
    XRenderPictFormat *format;
    uint32_t width;
    uint32_t height;
    uint32_t cell_w;
    uint32_t cell_h;
    uint32_t ascent;
    char *family;
    uint32_t size_pt;
    BittyColor *colors;
} BittyRender;

static BittyRender *bitty_render_ctx(uint64_t handle) {
    if (handle == 0) {
        return NULL;
    }
    return (BittyRender *)(uintptr_t)handle;
}

/* XRender colours are premultiplied; XftColorAllocValue takes the same shape. */
static XRenderColor bitty_premultiplied(uint32_t argb) {
    uint32_t a = (argb >> 24u) & 0xFFu;
    uint32_t r = (argb >> 16u) & 0xFFu;
    uint32_t g = (argb >> 8u) & 0xFFu;
    uint32_t b = argb & 0xFFu;
    uint32_t pr = (r * a + 127u) / 255u;
    uint32_t pg = (g * a + 127u) / 255u;
    uint32_t pb = (b * a + 127u) / 255u;
    XRenderColor c;
    c.red = (unsigned short)(pr * 257u);
    c.green = (unsigned short)(pg * 257u);
    c.blue = (unsigned short)(pb * 257u);
    c.alpha = (unsigned short)(a * 257u);
    return c;
}

static void bitty_measure(BittyRender *r) {
    r->cell_w = (uint32_t)r->font->max_advance_width;
    if (r->cell_w == 0u) {
        XGlyphInfo extents;
        static const FcChar8 probe[] = "M";
        XftTextExtentsUtf8(r->dpy, r->font, probe, 1, &extents);
        r->cell_w = (uint32_t)extents.xOff;
    }
    if (r->cell_w == 0u) {
        r->cell_w = 1u;
    }
    int height = r->font->ascent + r->font->descent;
    r->cell_h = height > 0 ? (uint32_t)height : 1u;
    r->ascent = (uint32_t)r->font->ascent;
}

/* Open the configured family at `size_pt`, falling back to generic monospace
   faces so a missing Nerd Font degrades instead of refusing to start. */
static XftFont *bitty_open_font(Display *dpy, int screen, const char *family, uint32_t size_pt) {
    if (family == NULL) {
        return NULL;
    }
    size_t len = strlen(family);
    char *pattern = (char *)malloc(len + 24u);
    if (pattern == NULL) {
        return NULL;
    }
    memcpy(pattern, family, len);
    snprintf(pattern + len, 24u, ":size=%u", size_pt);
    XftFont *font = XftFontOpenName(dpy, screen, pattern);
    free(pattern);
    if (font != NULL) {
        return font;
    }
    char fallback[64];
    snprintf(fallback, sizeof(fallback), "monospace:size=%u", size_pt);
    font = XftFontOpenName(dpy, screen, fallback);
    if (font != NULL) {
        return font;
    }
    snprintf(fallback, sizeof(fallback), "DejaVu Sans Mono:size=%u", size_pt);
    font = XftFontOpenName(dpy, screen, fallback);
    if (font != NULL) {
        return font;
    }
    return XftFontOpenName(dpy, screen, "fixed");
}

/* Decode one UTF-8 scalar at `*pos`, advancing it. Returns 0 for malformed
   input so callers can fall back to drawing the whole run as-is. */
static uint32_t bitty_utf8_next(const uint8_t *bytes, uint64_t len, uint64_t *pos) {
    uint64_t i = *pos;
    if (bytes == NULL || i >= len) {
        return 0u;
    }
    uint8_t lead = bytes[i];
    uint32_t cp = 0u;
    uint64_t need = 0u;
    if (lead < 0x80u) {
        cp = lead;
    } else if ((lead & 0xE0u) == 0xC0u) {
        cp = lead & 0x1Fu;
        need = 1u;
    } else if ((lead & 0xF0u) == 0xE0u) {
        cp = lead & 0x0Fu;
        need = 2u;
    } else if ((lead & 0xF8u) == 0xF0u) {
        cp = lead & 0x07u;
        need = 3u;
    } else {
        return 0u;
    }
    if (len - i - 1u < need) {
        return 0u;
    }
    for (uint64_t k = 1u; k <= need; k++) {
        uint8_t next = bytes[i + k];
        if ((next & 0xC0u) != 0x80u) {
            return 0u;
        }
        cp = (cp << 6u) | (uint32_t)(next & 0x3Fu);
    }
    if (cp == 0u || (need == 1u && cp < 0x80u) || (need == 2u && cp < 0x800u)
        || (need == 3u && cp < 0x10000u) || cp > 0x10FFFFu
        || (cp >= 0xD800u && cp <= 0xDFFFu)) {
        return 0u;
    }
    if (pos != NULL) {
        *pos = i + need + 1u;
    }
    return cp;
}

/* Open `name` (a family or generic alias) at a tenths-based size such as 190
   for 19pt or 184 for 18.4pt, optionally narrowed to fonts carrying `cp`. */
static XftFont *bitty_open_at(BittyRender *r, const char *name, uint32_t cp,
                              uint32_t size_tenths) {
    size_t nlen = strlen(name);
    size_t room = nlen + 48u;
    char *pattern = (char *)malloc(room);
    if (pattern == NULL) {
        return NULL;
    }
    int whole = size_tenths % 10u == 0u;
    if (cp != 0u) {
        if (whole) {
            snprintf(pattern, room, "%s:charset=%x:size=%u", name, cp, size_tenths / 10u);
        } else {
            snprintf(pattern, room, "%s:charset=%x:size=%u.%u", name, cp,
                     size_tenths / 10u, size_tenths % 10u);
        }
    } else if (whole) {
        snprintf(pattern, room, "%s:size=%u", name, size_tenths / 10u);
    } else {
        snprintf(pattern, room, "%s:size=%u.%u", name, size_tenths / 10u,
                 size_tenths % 10u);
    }
    XftFont *font = XftFontOpenName(r->dpy, r->screen, pattern);
    free(pattern);
    return font;
}

/* Reopen a face smaller when its glyph run is wider than the cells it must
   fill. The replacement becomes the caller's cached font. */
static XftFont *bitty_fit_face(BittyRender *r, XftFont *font, const char *name,
                               uint32_t cp, const uint8_t *bytes, uint64_t len,
                               uint32_t cells) {
    if (font == NULL || bytes == NULL || len == 0u || cells == 0u || r->cell_w == 0u) {
        return font;
    }
    uint64_t limit = (uint64_t)cells * (uint64_t)r->cell_w;
    XGlyphInfo extents;
    memset(&extents, 0, sizeof(extents));
    XftTextExtentsUtf8(r->dpy, font, (const FcChar8 *)bytes, (int)len, &extents);
    if (extents.xOff <= 0 || (uint64_t)extents.xOff <= limit) {
        return font;
    }
    /* size_pt * limit / xOff, rounded down to one decimal place. */
    uint64_t tenths = ((uint64_t)r->size_pt * limit * 10u) / (uint64_t)extents.xOff;
    if (tenths < 10u) {
        tenths = 10u;
    }
    XftFont *fitted = bitty_open_at(r, name, cp, (uint32_t)tenths);
    if (fitted == NULL) {
        return font;
    }
    XftFontClose(r->dpy, font);
    return fitted;
}

/* Open one bold and/or italic face of the configured family: the same family
   with the `:bold` and `:italic` traits appended before the size. */
static XftFont *bitty_open_face(BittyRender *r, uint32_t face) {
    const char *bold = (face & 1u) != 0u ? ":bold" : "";
    const char *italic = (face & 2u) != 0u ? ":italic" : "";
    size_t room = strlen(r->family) + strlen(bold) + strlen(italic) + 1u;
    char *name = (char *)malloc(room);
    if (name == NULL) {
        return NULL;
    }
    snprintf(name, room, "%s%s%s", r->family, bold, italic);
    XftFont *font = bitty_open_at(r, name, 0u, r->size_pt * 10u);
    free(name);
    return font;
}

/* Close every lazily opened face and forget which scalars had no glyph, so a
   zoom starts from a clean size and a fresh pattern. */
static void bitty_close_faces(BittyRender *r) {
    for (uint32_t i = 0; i < 4u; i++) {
        if (r->faces[i] != NULL) {
            XftFontClose(r->dpy, r->faces[i]);
            r->faces[i] = NULL;
        }
    }
    for (uint32_t i = 0; i < BITTY_RENDER_FALLBACK; i++) {
        if (r->fallback[i] != NULL) {
            XftFontClose(r->dpy, r->fallback[i]);
            r->fallback[i] = NULL;
        }
        r->fallback_cells[i] = 0u;
    }
    r->fallback_len = 0u;
    if (r->emoji != NULL) {
        XftFontClose(r->dpy, r->emoji);
        r->emoji = NULL;
    }
    memset(r->missing, 0, sizeof(r->missing));
}

/* Copy the configured family into the context; reject empty, overlong or
   embedded NUL names so a pattern string cannot be malformed. */
static int bitty_set_family(BittyRender *r, const uint8_t *family, uint64_t len) {
    if (family == NULL || len == 0u || len > 200u) {
        return 1;
    }
    for (uint64_t i = 0u; i < len; i++) {
        if (family[i] == 0u) {
            return 1;
        }
    }
    char *copy = (char *)malloc((size_t)len + 1u);
    if (copy == NULL) {
        return 1;
    }
    memcpy(copy, family, (size_t)len);
    copy[len] = '\0';
    free(r->family);
    r->family = copy;
    return 0;
}

uint64_t bitty_render_open(uint64_t x11_handle, const uint8_t *family, uint64_t family_len,
                           uint32_t size_pt) {
    if (x11_handle == 0 || size_pt == 0u) {
        return 0;
    }
    Window win = (Window)x11_handle;
    Display *dpy = XOpenDisplay(NULL);
    if (dpy == NULL) {
        return 0;
    }
    int screen = DefaultScreen(dpy);
    XWindowAttributes attrs;
    if (XGetWindowAttributes(dpy, win, &attrs) == 0 || attrs.visual == NULL) {
        XCloseDisplay(dpy);
        return 0;
    }
    BittyRender *r = (BittyRender *)calloc(1, sizeof(BittyRender));
    if (r == NULL) {
        XCloseDisplay(dpy);
        return 0;
    }
    r->dpy = dpy;
    r->win = win;
    r->visual = attrs.visual;
    r->colormap = attrs.colormap;
    r->screen = screen;
    r->depth = attrs.depth;
    r->width = (uint32_t)(attrs.width > 0 ? attrs.width : 1);
    r->height = (uint32_t)(attrs.height > 0 ? attrs.height : 1);
    r->format = XRenderFindVisualFormat(dpy, r->visual);
    if (r->format == NULL) {
        free(r);
        XCloseDisplay(dpy);
        return 0;
    }
    if (bitty_set_family(r, family, family_len) != 0) {
        free(r);
        XCloseDisplay(dpy);
        return 0;
    }
    r->size_pt = size_pt;
    r->font = bitty_open_font(dpy, screen, r->family, size_pt);
    if (r->font == NULL) {
        free(r->family);
        free(r);
        XCloseDisplay(dpy);
        return 0;
    }
    r->draw = XftDrawCreate(dpy, win, r->visual, r->colormap);
    if (r->draw == NULL) {
        XftFontClose(dpy, r->font);
        free(r->family);
        free(r);
        XCloseDisplay(dpy);
        return 0;
    }
    r->dest = XRenderCreatePicture(dpy, win, r->format, 0, NULL);
    if (r->dest == None) {
        XftDrawDestroy(r->draw);
        XftFontClose(dpy, r->font);
        free(r->family);
        free(r);
        XCloseDisplay(dpy);
        return 0;
    }
    r->colors = (BittyColor *)calloc(BITTY_RENDER_COLOR_CACHE, sizeof(BittyColor));
    if (r->colors == NULL) {
        XRenderFreePicture(dpy, r->dest);
        XftDrawDestroy(r->draw);
        XftFontClose(dpy, r->font);
        free(r->family);
        free(r);
        XCloseDisplay(dpy);
        return 0;
    }
    bitty_measure(r);
    return (uint64_t)(uintptr_t)r;
}

uint64_t bitty_render_metrics(uint64_t handle) {
    BittyRender *r = bitty_render_ctx(handle);
    if (r == NULL) {
        return 0;
    }
    return ((uint64_t)r->cell_w << 32u) | (uint64_t)r->cell_h;
}

uint32_t bitty_render_ascent(uint64_t handle) {
    BittyRender *r = bitty_render_ctx(handle);
    return r == NULL ? 0u : r->ascent;
}

uint32_t bitty_render_font_size(uint64_t handle) {
    BittyRender *r = bitty_render_ctx(handle);
    return r == NULL ? 0u : r->size_pt;
}

int32_t bitty_render_set_font(uint64_t handle, uint32_t size_pt) {
    BittyRender *r = bitty_render_ctx(handle);
    if (r == NULL || size_pt == 0u || r->family == NULL) {
        return 1;
    }
    XftFont *font = bitty_open_font(r->dpy, r->screen, r->family, size_pt);
    if (font == NULL) {
        return 1;
    }
    bitty_close_faces(r);
    if (r->font != NULL) {
        XftFontClose(r->dpy, r->font);
    }
    r->font = font;
    r->size_pt = size_pt;
    bitty_measure(r);
    return 0;
}

int32_t bitty_render_resize(uint64_t handle, uint32_t width, uint32_t height) {
    BittyRender *r = bitty_render_ctx(handle);
    if (r == NULL || width == 0u || height == 0u) {
        return 1;
    }
    r->width = width;
    r->height = height;
    return 0;
}

static XftColor *bitty_color(BittyRender *r, uint32_t argb) {
    for (uint32_t i = 0; i < BITTY_RENDER_COLOR_CACHE; i++) {
        if (r->colors[i].used != 0 && r->colors[i].argb == argb) {
            return &r->colors[i].color;
        }
    }
    uint32_t slot = argb % BITTY_RENDER_COLOR_CACHE;
    BittyColor *entry = &r->colors[slot];
    if (entry->used != 0) {
        XftColorFree(r->dpy, r->visual, r->colormap, &entry->color);
        entry->used = 0;
    }
    XRenderColor color = bitty_premultiplied(argb);
    if (XftColorAllocValue(r->dpy, r->visual, r->colormap, &color, &entry->color) == 0) {
        return NULL;
    }
    entry->argb = argb;
    entry->used = 1;
    return &entry->color;
}

int32_t bitty_render_clear(uint64_t handle, uint32_t argb) {
    BittyRender *r = bitty_render_ctx(handle);
    if (r == NULL) {
        return 1;
    }
    return bitty_render_fill(handle, 0u, 0u, r->width, r->height, argb);
}

int32_t bitty_render_fill(uint64_t handle, uint32_t x, uint32_t y, uint32_t w,
                          uint32_t h, uint32_t argb) {
    BittyRender *r = bitty_render_ctx(handle);
    if (r == NULL || r->dest == None) {
        return 1;
    }
    if (x >= r->width || y >= r->height || w == 0u || h == 0u) {
        return 0;
    }
    if (x + w > r->width) {
        w = r->width - x;
    }
    if (y + h > r->height) {
        h = r->height - y;
    }
    XRenderColor color = bitty_premultiplied(argb);
    Picture solid = XRenderCreateSolidFill(r->dpy, &color);
    if (solid == None) {
        return 2;
    }
    XRenderComposite(r->dpy, PictOpSrc, solid, None, r->dest, 0, 0, 0, 0,
                     (int)x, (int)y, (unsigned int)w, (unsigned int)h);
    XRenderFreePicture(r->dpy, solid);
    return 0;
}

int32_t bitty_render_text(uint64_t handle, uint32_t x, uint32_t baseline,
                          uint32_t argb, const uint8_t *bytes, uint64_t len) {
    BittyRender *r = bitty_render_ctx(handle);
    if (r == NULL || bytes == NULL || len == 0u) {
        return 1;
    }
    XftColor *color = bitty_color(r, argb);
    if (color == NULL) {
        return 2;
    }
    XftDrawStringUtf8(r->draw, color, r->font, (int)x, (int)baseline,
                      (const FcChar8 *)bytes, (int)len);
    return 0;
}

/* First scalar of a run plus whether the run carries a variation selector, so
   the fallback chooser knows an emoji presentation was requested. */
static uint32_t bitty_run_info(const uint8_t *bytes, uint64_t len, uint64_t *first_len,
                               int *variation) {
    uint64_t pos = 0u;
    uint32_t cp = bitty_utf8_next(bytes, len, &pos);
    if (first_len != NULL) {
        *first_len = pos;
    }
    if (variation != NULL) {
        *variation = 0;
        uint64_t walk = pos;
        while (walk < len) {
            uint32_t next = bitty_utf8_next(bytes, len, &walk);
            if (next == 0u) {
                break;
            }
            if (next == 0xFE0Fu) {
                *variation = 1;
                break;
            }
        }
    }
    return cp;
}

/* Pick the font for one cell's first scalar: colour emoji, the cell's bold or
   italic face, the primary face, a known-missing scalar, an open fallback or a
   newly opened charset fallback. Returns NULL only when the colour cache itself
   fails. */
static XftFont *bitty_pick_face(BittyRender *r, uint32_t face, uint32_t cp, uint32_t cells,
                                int variation, const uint8_t *bytes, uint64_t first_len) {
    int emoji_shape = (cells == 2u
                       && ((cp >= 0x2300u && cp <= 0x2BFFu) || (cp >= 0x1F000u && cp <= 0x1FAFFu)))
                      || variation != 0;
    if (emoji_shape) {
        if (r->emoji == NULL) {
            r->emoji = bitty_open_at(r, "emoji", 0u, r->size_pt * 10u);
        }
        if (r->emoji != NULL && XftCharExists(r->dpy, r->emoji, (FcChar32)cp) != 0) {
            r->emoji = bitty_fit_face(r, r->emoji, "emoji", 0u, bytes, first_len, cells);
            return r->emoji;
        }
    }
    if (face != 0u) {
        if (r->faces[face] == NULL) {
            r->faces[face] = bitty_open_face(r, face);
        }
        if (r->faces[face] != NULL && XftCharExists(r->dpy, r->faces[face], (FcChar32)cp) != 0) {
            return r->faces[face];
        }
    }
    if (XftCharExists(r->dpy, r->font, (FcChar32)cp) != 0) {
        return r->font;
    }
    if (r->missing[cp % BITTY_RENDER_MISSING] == cp) {
        return r->font;
    }
    for (uint32_t i = 0; i < r->fallback_len; i++) {
        if (r->fallback[i] != NULL && r->fallback_cells[i] == cells
            && XftCharExists(r->dpy, r->fallback[i], (FcChar32)cp) != 0) {
            return r->fallback[i];
        }
    }
    if (r->fallback_len < BITTY_RENDER_FALLBACK) {
        XftFont *fresh = bitty_open_at(r, r->family, cp, r->size_pt * 10u);
        if (fresh != NULL) {
            if (XftCharExists(r->dpy, fresh, (FcChar32)cp) != 0) {
                fresh = bitty_fit_face(r, fresh, r->family, cp, bytes, first_len, cells);
                if (fresh != NULL) {
                    uint32_t slot = r->fallback_len;
                    r->fallback[slot] = fresh;
                    r->fallback_cells[slot] = cells;
                    r->fallback_len = slot + 1u;
                    return fresh;
                }
            } else {
                XftFontClose(r->dpy, fresh);
            }
        }
        r->missing[cp % BITTY_RENDER_MISSING] = cp;
    }
    return r->font;
}

/* Draw one cell's text. The cell width and face kind are validated here, then
   the font is chosen per glyph so a scalar the configured face lacks still
   paints instead of showing a tofu box. */
int32_t bitty_render_cell(uint64_t handle, uint32_t x, uint32_t baseline, uint32_t argb,
                          uint32_t cells, uint32_t face, const uint8_t *bytes, uint64_t len) {
    BittyRender *r = bitty_render_ctx(handle);
    if (r == NULL || bytes == NULL || len == 0u) {
        return 1;
    }
    if (cells != 1u && cells != 2u) {
        return 1;
    }
    if (face > 3u) {
        return 1;
    }
    uint64_t first_len = 0u;
    int variation = 0;
    uint32_t cp = bitty_run_info(bytes, len, &first_len, &variation);
    if (cp == 0u) {
        return bitty_render_text(handle, x, baseline, argb, bytes, len);
    }
    XftFont *font = bitty_pick_face(r, face, cp, cells, variation, bytes, first_len);
    if (font == NULL) {
        return 2;
    }
    XftColor *color = bitty_color(r, argb);
    if (color == NULL) {
        return 2;
    }
    /* Emoji keep only their first scalar: colour fonts ignore the rest and a
       trailing variation selector would otherwise widen the run. */
    uint64_t draw_len = (font == r->emoji) ? first_len : len;
    XftDrawStringUtf8(r->draw, color, font, (int)x, (int)baseline,
                      (const FcChar8 *)bytes, (int)draw_len);
    return 0;
}

/* Scale and composite one straight-RGBA texture. The Kitty placement decides
   the crop and target rectangle; this function only needs pixels. Nearest
   sampling keeps scaled fixture pixels exact enough for acceptance, and
   premultiplying here matches XRender's ARGB32 convention. */
int32_t bitty_render_image(uint64_t handle, uint32_t x, uint32_t y, uint32_t w,
                           uint32_t h, uint32_t tex_w, uint32_t tex_h, uint32_t src_x,
                           uint32_t src_y, uint32_t src_w, uint32_t src_h,
                           const uint8_t *rgba, uint64_t rgba_len) {
    BittyRender *r = bitty_render_ctx(handle);
    if (r == NULL || rgba == NULL || r->dest == None) {
        return 1;
    }
    if (r->depth != 32 || w == 0u || h == 0u) {
        return 2;
    }
    if (tex_w == 0u || tex_h == 0u || src_w == 0u || src_h == 0u
        || src_x >= tex_w || src_y >= tex_h || src_w > tex_w - src_x
        || src_h > tex_h - src_y || rgba_len < (uint64_t)tex_w * (uint64_t)tex_h * 4u) {
        return 1;
    }
    if (x >= r->width || y >= r->height) {
        return 0;
    }
    if (x + w > r->width) {
        w = r->width - x;
    }
    if (y + h > r->height) {
        h = r->height - y;
    }

    uint32_t *pixels = (uint32_t *)malloc((size_t)w * (size_t)h * sizeof(uint32_t));
    if (pixels == NULL) {
        return 3;
    }
    for (uint32_t dy = 0u; dy < h; dy++) {
        uint32_t sy = src_y + (uint32_t)(((uint64_t)dy * (uint64_t)src_h) / (uint64_t)h);
        if (sy >= tex_h) {
            sy = tex_h - 1u;
        }
        for (uint32_t dx = 0u; dx < w; dx++) {
            uint32_t sx = src_x + (uint32_t)(((uint64_t)dx * (uint64_t)src_w) / (uint64_t)w);
            if (sx >= tex_w) {
                sx = tex_w - 1u;
            }
            const uint8_t *p = rgba + ((size_t)sy * (size_t)tex_w + (size_t)sx) * 4u;
            uint32_t a = p[3];
            uint32_t pr = ((uint32_t)p[0] * a + 127u) / 255u;
            uint32_t pg = ((uint32_t)p[1] * a + 127u) / 255u;
            uint32_t pb = ((uint32_t)p[2] * a + 127u) / 255u;
            pixels[(size_t)dy * (size_t)w + (size_t)dx] = (a << 24u) | (pr << 16u) | (pg << 8u) | pb;
        }
    }

    XImage *image = XCreateImage(r->dpy, r->visual, 32u, ZPixmap, 0, (char *)pixels,
                                 (unsigned int)w, (unsigned int)h, 32, 0);
    if (image == NULL) {
        free(pixels);
        return 3;
    }
    Pixmap pixmap = XCreatePixmap(r->dpy, r->win, (unsigned int)w, (unsigned int)h, 32u);
    if (pixmap == None) {
        XDestroyImage(image);
        return 3;
    }
    GC gc = XCreateGC(r->dpy, pixmap, 0u, NULL);
    if (gc == NULL) {
        XFreePixmap(r->dpy, pixmap);
        XDestroyImage(image);
        return 3;
    }
    XPutImage(r->dpy, pixmap, gc, image, 0, 0, 0, 0, (unsigned int)w, (unsigned int)h);
    XFreeGC(r->dpy, gc);
    image->data = NULL;
    XDestroyImage(image);
    free(pixels);

    XRenderPictFormat *format = XRenderFindStandardFormat(r->dpy, PictStandardARGB32);
    if (format == NULL) {
        XFreePixmap(r->dpy, pixmap);
        return 2;
    }
    Picture source = XRenderCreatePicture(r->dpy, pixmap, format, 0u, NULL);
    if (source == None) {
        XFreePixmap(r->dpy, pixmap);
        return 3;
    }
    XRenderComposite(r->dpy, PictOpOver, source, None, r->dest, 0, 0, 0, 0,
                     (int)x, (int)y, (unsigned int)w, (unsigned int)h);
    XRenderFreePicture(r->dpy, source);
    XFreePixmap(r->dpy, pixmap);
    return 0;
}

int32_t bitty_render_flush(uint64_t handle) {
    BittyRender *r = bitty_render_ctx(handle);
    if (r == NULL) {
        return 1;
    }
    XFlush(r->dpy);
    return 0;
}

int32_t bitty_render_close(uint64_t handle) {
    BittyRender *r = bitty_render_ctx(handle);
    if (r == NULL) {
        return 1;
    }
    if (r->colors != NULL) {
        for (uint32_t i = 0; i < BITTY_RENDER_COLOR_CACHE; i++) {
            if (r->colors[i].used != 0) {
                XftColorFree(r->dpy, r->visual, r->colormap, &r->colors[i].color);
            }
        }
        free(r->colors);
        r->colors = NULL;
    }
    if (r->dest != None) {
        XRenderFreePicture(r->dpy, r->dest);
        r->dest = None;
    }
    if (r->draw != NULL) {
        XftDrawDestroy(r->draw);
        r->draw = NULL;
    }
    bitty_close_faces(r);
    if (r->font != NULL) {
        XftFontClose(r->dpy, r->font);
        r->font = NULL;
    }
    free(r->family);
    r->family = NULL;
    XCloseDisplay(r->dpy);
    r->dpy = NULL;
    free(r);
    return 0;
}
