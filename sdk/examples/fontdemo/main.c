/* A window with anti-aliased TrueType text: several fonts, sizes, UTF-8. Closes on request or after 60 s. */
#include <stdio.h>
#include <stdlib.h>
#include "os_api.h"
#include "qar_font.h"

#define W 560
#define H 330
int main(void) {
    uint32_t *px = malloc(W * H * 4); qar_canvas c = { px, W, H };
    qar_fill(&c, 0, 0, W, H, 0xFAFAF5);
    qar_font *title = qar_font_open(qar_font_sans_bold, qar_font_sans_bold_end - qar_font_sans_bold, 30);
    qar_font *sans = qar_font_open(qar_font_sans, qar_font_sans_end - qar_font_sans, 18);
    qar_font *ital = qar_font_open(qar_font_sans_italic, qar_font_sans_italic_end - qar_font_sans_italic, 18);
    qar_font *serif = qar_font_open(qar_font_serif, qar_font_serif_end - qar_font_serif, 20);
    qar_font *mono = qar_font_open(qar_font_mono, qar_font_mono_end - qar_font_mono, 15);
    qar_font *small = qar_font_open(qar_font_sans, qar_font_sans_end - qar_font_sans, 12);
    if (!title || !sans || !ital || !serif || !mono || !small) { puts("FONTDEMO font open failed"); return 1; }
    qar_font_draw(&c, title, 20, 46, "TrueType text on QAR-OS", 0x1A237E);
    qar_font_draw(&c, sans, 20, 84, "Sans: The quick brown fox jumps over the lazy dog.", 0x202020);
    qar_font_draw(&c, ital, 20, 114, "Italic: Pack my box with five dozen liquor jugs.", 0x4A148C);
    qar_font_draw(&c, serif, 20, 146, "Serif: Sphinx of black quartz, judge my vow.", 0x1B5E20);
    qar_font_draw(&c, mono, 20, 176, "Mono: int main(void) { return 0; }  // 0123456789", 0xB71C1C);
    qar_font_draw(&c, sans, 20, 212, "Unicode: \xC3\xA9 \xC3\xA8 \xC3\xBC \xC3\xB1  \xCE\xA9 \xCE\xB1 \xCE\xB2  \xE2\x82\xAC  \xD0\x96 \xD0\xB6  \xE2\x86\x92  \xE2\x9C\x93", 0x202020);
    qar_font_draw(&c, small, 20, 244, "12 px text keeps readable edges with anti-aliasing and hinting.", 0x555555);
    qar_font_draw(&c, small, 20, 262, "Fonts: DejaVu (Bitstream Vera licence). Engine: FreeType 2.15.", 0x555555);
    qar_fill(&c, 20, 280, 520, 2, 0x1A237E);
    qar_font_draw(&c, sans, 20, 312, "Close this window to exit.", 0x202020);
    struct qar_win_create wc = { 120, 140, W, H, 0, "Font demo" };
    int win = os_win_create(&wc); if (win < 0) { printf("FONTDEMO no window %d\n", win); return 1; }
    os_win_present(win, px, W * 4, NULL);
    puts("FONTDEMO READY");
    uint64_t t0 = os_uptime_ms();
    for (;;) {
        struct qar_event e; int r = os_win_poll(&e, 500);
        if (r > 0 && e.type == QAR_EV_CLOSE) break;
        if (r < 0 || os_uptime_ms() - t0 > 60000) break;
    }
    os_win_destroy(win); puts("FONTDEMO DONE");
    return 0;
}
