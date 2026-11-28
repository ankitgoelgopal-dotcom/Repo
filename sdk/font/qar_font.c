#include <stdlib.h>
#include <string.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include "qar_font.h"

#define CACHE 512
struct glyph { int used; uint32_t cp; unsigned char *a; int w, h, left, top, adv; };
struct qar_font { FT_Face face; int px, asc, desc, height; struct glyph cache[CACHE]; };
static FT_Library lib;

qar_font *qar_font_open(const void *data, size_t len, int px) {
    if (px < 4 || px > 512) return NULL;
    if (!lib && FT_Init_FreeType(&lib)) return NULL;
    qar_font *f = calloc(1, sizeof *f); if (!f) return NULL;
    if (FT_New_Memory_Face(lib, data, (FT_Long)len, 0, &f->face)) { free(f); return NULL; }
    if (FT_Set_Pixel_Sizes(f->face, 0, px)) { FT_Done_Face(f->face); free(f); return NULL; }
    f->px = px;
    FT_Size_Metrics *m = &f->face->size->metrics;
    f->asc = (int)((m->ascender + 63) >> 6); f->desc = (int)((-m->descender + 63) >> 6); f->height = (int)((m->height + 63) >> 6);
    return f;
}
void qar_font_close(qar_font *f) {
    if (!f) return;
    for (int i = 0; i < CACHE; i++) free(f->cache[i].a);
    FT_Done_Face(f->face); free(f);
}
int qar_font_ascent(const qar_font *f)  { return f->asc; }
int qar_font_descent(const qar_font *f) { return f->desc; }
int qar_font_height(const qar_font *f)  { return f->height; }

static uint32_t next_cp(const unsigned char **p) {                       /* UTF-8 decoder; invalid bytes become U+FFFD */
    const unsigned char *s = *p; uint32_t c = *s++;
    if (c < 0x80) { *p = s; return c; }
    int n = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : -1;
    if (n < 0 || c > 0xF4) { *p = s; return 0xFFFD; }
    c &= 0x3F >> n;
    for (int i = 0; i < n; i++) { if ((*s & 0xC0) != 0x80) { *p = s; return 0xFFFD; } c = c << 6 | (*s++ & 0x3F); }
    *p = s; return (c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) ? 0xFFFD : c;
}
static struct glyph *get(qar_font *f, uint32_t cp) {
    struct glyph *g = &f->cache[(cp * 2654435761u) % CACHE];
    if (g->used && g->cp == cp) return g;
    free(g->a); memset(g, 0, sizeof *g);
    FT_UInt gi = FT_Get_Char_Index(f->face, cp);
    if (FT_Load_Glyph(f->face, gi, FT_LOAD_DEFAULT) || FT_Render_Glyph(f->face->glyph, FT_RENDER_MODE_NORMAL)) { g->used = 1; g->cp = cp; return g; }
    FT_GlyphSlot s = f->face->glyph; FT_Bitmap *b = &s->bitmap;
    g->used = 1; g->cp = cp; g->w = (int)b->width; g->h = (int)b->rows; g->left = s->bitmap_left; g->top = s->bitmap_top; g->adv = (int)((s->advance.x + 32) >> 6);
    if (g->w && g->h && b->pixel_mode == FT_PIXEL_MODE_GRAY && (g->a = malloc((size_t)g->w * g->h)))
        for (int y = 0; y < g->h; y++) memcpy(g->a + (size_t)y * g->w, b->buffer + (long)y * b->pitch, (size_t)g->w);
    else if (g->a == NULL) g->w = g->h = 0;
    return g;
}
static int kern(qar_font *f, uint32_t a, uint32_t b) {
    if (!a || !FT_HAS_KERNING(f->face)) return 0;
    FT_Vector k; if (FT_Get_Kerning(f->face, FT_Get_Char_Index(f->face, a), FT_Get_Char_Index(f->face, b), FT_KERNING_DEFAULT, &k)) return 0;
    return (int)(k.x >> 6);
}
int qar_font_text_width(qar_font *f, const char *s) {
    int x = 0; uint32_t prev = 0; const unsigned char *p = (const unsigned char *)s;
    while (*p) { uint32_t cp = next_cp(&p); x += kern(f, prev, cp) + get(f, cp)->adv; prev = cp; }
    return x;
}
int qar_font_draw(qar_canvas *c, qar_font *f, int x, int base, const char *s, uint32_t color) {
    uint32_t prev = 0; const unsigned char *p = (const unsigned char *)s;
    unsigned cr = color >> 16 & 255, cg = color >> 8 & 255, cb = color & 255;
    while (*p) {
        uint32_t cp = next_cp(&p); x += kern(f, prev, cp); prev = cp;
        struct glyph *g = get(f, cp);
        for (int row = 0; row < g->h && g->a; row++) {
            int yy = base - g->top + row; if (yy < 0 || yy >= c->h) continue;
            for (int col = 0; col < g->w; col++) {
                int xx = x + g->left + col, a = g->a[(size_t)row * g->w + col];
                if (!a || xx < 0 || xx >= c->w) continue;
                uint32_t *d = &c->px[(long)yy * c->w + xx], o = *d;
                unsigned r = (cr * a + (o >> 16 & 255) * (255 - a) + 127) / 255, gg = (cg * a + (o >> 8 & 255) * (255 - a) + 127) / 255, b = (cb * a + (o & 255) * (255 - a) + 127) / 255;
                *d = r << 16 | gg << 8 | b;
            }
        }
        x += g->adv;
    }
    return x;
}
