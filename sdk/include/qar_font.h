/* TrueType/OpenType text for QAR-OS apps (FreeType). Link with: -lqarfont -lfreetype -lz  (+ -lqarfonts for the built-in fonts). */
#ifndef QAR_FONT_H
#define QAR_FONT_H
#include <stddef.h>
#include <stdint.h>
#include "qar_gfx.h"
typedef struct qar_font qar_font;

/* Opens a face from memory (TTF, OTF/CFF or WOFF 1); px = em size in pixels. The data must stay valid while the font is open. NULL on error. */
qar_font *qar_font_open(const void *data, size_t len, int px);
void qar_font_close(qar_font *f);
int  qar_font_ascent(const qar_font *f);       /* pixels above the baseline */
int  qar_font_descent(const qar_font *f);      /* pixels below the baseline (positive) */
int  qar_font_height(const qar_font *f);       /* recommended line height */
int  qar_font_text_width(qar_font *f, const char *utf8);
/* Draws anti-aliased UTF-8 text with its baseline at y; color = 0xRRGGBB. Returns the pen x after the text. */
int  qar_font_draw(qar_canvas *c, qar_font *f, int x, int baseline_y, const char *utf8, uint32_t color);

/* Built-in DejaVu fonts (Bitstream Vera licence, see sdk/fonts/LICENSE-DejaVu.txt); link -lqarfonts. Use as (data, end - data). */
extern const unsigned char qar_font_sans[], qar_font_sans_end[];
extern const unsigned char qar_font_sans_bold[], qar_font_sans_bold_end[];
extern const unsigned char qar_font_sans_italic[], qar_font_sans_italic_end[];
extern const unsigned char qar_font_mono[], qar_font_mono_end[];
extern const unsigned char qar_font_serif[], qar_font_serif_end[];
#endif
