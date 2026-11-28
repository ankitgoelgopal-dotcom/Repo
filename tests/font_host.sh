#!/usr/bin/env bash
# Builds FreeType + the fonttest app on the HOST and prints its output (used to cross-check the guest build).
set -euo pipefail
cd "$(dirname "$0")/.."; W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
FT=third_party/freetype; Z=third_party/zlib
for fv in sans:DejaVuSans sans_bold:DejaVuSans-Bold sans_italic:DejaVuSans-Oblique mono:DejaVuSansMono serif:DejaVuSerif; do
  sym="${fv%%:*}"; file="${fv##*:}"
  printf '\t.section .rodata\n\t.balign 16\n\t.globl qar_font_%s\n\t.globl qar_font_%s_end\nqar_font_%s:\n\t.incbin "%s/sdk/fonts/%s.ttf"\nqar_font_%s_end:\n\t.byte 0\n\t.section .note.GNU-stack,"",@progbits\n' "$sym" "$sym" "$sym" "$PWD" "$file" "$sym" > "$W/$sym.S"
done
srcs=""
for f in base/ftsystem base/ftinit base/ftdebug base/ftbase base/ftbbox base/ftbitmap base/ftglyph base/ftstroke base/ftsynth base/ftgasp base/ftfstype base/ftmm base/fttype1 gzip/ftgzip truetype/truetype sfnt/sfnt smooth/smooth raster/raster psnames/psmodule cff/cff psaux/psaux pshinter/pshinter; do srcs="$srcs $FT/src/$f.c"; done
zsrc=""; for f in adler32 compress crc32 deflate infback inffast inflate inftrees trees uncompr zutil; do zsrc="$zsrc $Z/$f.c"; done
gcc -O1 -w -std=gnu11 -U_FORTIFY_SOURCE -DFT2_BUILD_LIBRARY -I$FT/include -I$FT/src -I$Z -Isdk/zlib -iquote sdk/include -o "$W/ft" sdk/examples/fonttest/main.c sdk/font/qar_font.c $srcs $zsrc $W/*.S -lm
"$W/ft"
