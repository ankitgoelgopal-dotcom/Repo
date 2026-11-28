/* FreeType on QAR-OS. Prints font metrics and glyph bitmaps in a stable text form. CI checks the output against
 * (a) the same code built on the host and (b) an independent font parser (fontTools): tests/check_fonts.py. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include "qar_font.h"

static uint32_t crc32_buf(const unsigned char *p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    while (n--) { c ^= *p++; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1))); }
    return ~c;
}
static const struct { const char *name; const unsigned char *d, *e; } fonts[] = {
    { "sans", qar_font_sans, qar_font_sans_end }, { "sans_bold", qar_font_sans_bold, qar_font_sans_bold_end },
    { "sans_italic", qar_font_sans_italic, qar_font_sans_italic_end }, { "mono", qar_font_mono, qar_font_mono_end },
    { "serif", qar_font_serif, qar_font_serif_end } };
static const uint32_t chars[] = { 'A', 'a', 'g', 'W', '@', '1', 0xE9 /* e acute */, 0x20AC /* euro */, 0x3A9 /* omega */, 0x2603 /* snowman (not in every font) */ };
static const int sizes[] = { 12, 16, 24 };

int main(void) {
    FT_Library lib; if (FT_Init_FreeType(&lib)) { puts("FT FAIL init"); return 1; }
    FT_Int ma, mi, pa; FT_Library_Version(lib, &ma, &mi, &pa);
    printf("FT version %d.%d.%d\n", ma, mi, pa);
    int failures = 0;
    for (unsigned f = 0; f < sizeof fonts / sizeof *fonts; f++) {
        FT_Face face;
        if (FT_New_Memory_Face(lib, fonts[f].d, (FT_Long)(fonts[f].e - fonts[f].d), 0, &face)) { printf("FT FAIL open %s\n", fonts[f].name); failures++; continue; }
        printf("FT font=%s family=%s style=%s upem=%d glyphs=%ld asc=%d desc=%d\n", fonts[f].name, face->family_name, face->style_name,
               face->units_per_EM, face->num_glyphs, face->ascender, face->descender);
        for (unsigned s = 0; s < sizeof sizes / sizeof *sizes; s++) {
            FT_Set_Pixel_Sizes(face, 0, sizes[s]);
            for (unsigned c = 0; c < sizeof chars / sizeof *chars; c++) {
                FT_UInt gi = FT_Get_Char_Index(face, chars[c]);
                if (!gi) { printf("FT glyph font=%s size=%d cp=%04X missing\n", fonts[f].name, sizes[s], chars[c]); continue; }
                FT_Load_Glyph(face, gi, FT_LOAD_NO_HINTING);
                long linear = face->glyph->linearHoriAdvance;                       /* unhinted advance, 16.16 pixels */
                FT_Load_Glyph(face, gi, FT_LOAD_DEFAULT); FT_Render_Glyph(face->glyph, FT_RENDER_MODE_NORMAL);
                FT_GlyphSlot g = face->glyph; FT_Bitmap *b = &g->bitmap;
                unsigned char *packed = malloc((size_t)b->width * b->rows + 1);
                for (unsigned y = 0; y < b->rows; y++) memcpy(packed + (size_t)y * b->width, b->buffer + (long)y * b->pitch, b->width);
                printf("FT glyph font=%s size=%d cp=%04X gid=%u linear=%ld w=%u h=%u left=%d top=%d adv=%ld crc=%08X\n", fonts[f].name, sizes[s], chars[c], gi,
                       linear, b->width, b->rows, g->bitmap_left, g->bitmap_top, (long)(g->advance.x >> 6), crc32_buf(packed, (size_t)b->width * b->rows));
                free(packed);
            }
        }
        FT_Done_Face(face);
    }
    /* the app-level API: width of a string, drawing into a canvas, UTF-8 */
    qar_font *q = qar_font_open(qar_font_sans, qar_font_sans_end - qar_font_sans, 20);
    if (!q) { puts("FT FAIL qar_font_open"); return 1; }
    uint32_t *px = calloc(400 * 40, 4); qar_canvas cv = { px, 400, 40 };
    for (int i = 0; i < 400 * 40; i++) px[i] = 0xFFFFFF;
    int w = qar_font_text_width(q, "Hello, QAR-OS! \xC3\xA9\xE2\x82\xAC");
    int end = qar_font_draw(&cv, q, 4, 28, "Hello, QAR-OS! \xC3\xA9\xE2\x82\xAC", 0x000000);
    unsigned dark = 0, gray = 0; for (int i = 0; i < 400 * 40; i++) { unsigned v = px[i] & 255; if (v < 64) dark++; else if (v < 224) gray++; }
    printf("FT text width=%d end=%d asc=%d desc=%d height=%d dark=%u gray=%u crc=%08X\n", w, end, qar_font_ascent(q), qar_font_descent(q), qar_font_height(q), dark, gray, crc32_buf((unsigned char *)px, 400 * 40 * 4));
    if (end - 4 != w || dark < 100 || gray < 100) { puts("FT FAIL text drawing"); failures++; }
    qar_font_close(q); free(px);
    printf("FONTTEST DONE fail=%d\n", failures);
    return failures ? 1 : 0;
}
