#!/usr/bin/env python3
"""Checks fonttest output against an independent font parser (fontTools) and, optionally, against the same code built on the host.
usage: check_fonts.py <guest_log> [host_output]"""
import os, re, sys
from fontTools.ttLib import TTFont

root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "sdk", "fonts")
files = {"sans": "DejaVuSans", "sans_bold": "DejaVuSans-Bold", "sans_italic": "DejaVuSans-Oblique", "mono": "DejaVuSansMono", "serif": "DejaVuSerif"}
fonts = {k: TTFont(os.path.join(root, v + ".ttf")) for k, v in files.items()}
ft_lines = lambda path: [l.strip() for l in open(path, errors="replace").read().replace("\r", "").split("\n") if l.startswith("FT ")]
guest = ft_lines(sys.argv[1]); checks = fails = 0
def check(ok, what):
    global checks, fails
    checks += 1
    if not ok: fails += 1; print("FONT FAIL:", what)

check(any(l.startswith("FT version 2.15") for l in guest), "FreeType 2.15 reported")
for l in guest:
    m = re.match(r"FT font=(\w+) family=(.+?) style=(.+?) upem=(\d+) glyphs=(\d+) asc=(-?\d+) desc=(-?\d+)", l)
    if m:
        name, fam, sty, upem, n, asc, desc = m.groups(); f = fonts[name]
        check(int(upem) == f["head"].unitsPerEm, f"{name}: units per em")
        check(int(n) == f["maxp"].numGlyphs, f"{name}: glyph count {n} vs {f['maxp'].numGlyphs}")
        check(int(asc) == f["hhea"].ascent and int(desc) == f["hhea"].descent, f"{name}: ascender/descender")
        check(fam == f["name"].getDebugName(1), f"{name}: family name {fam!r}")
        continue
    m = re.match(r"FT glyph font=(\w+) size=(\d+) cp=([0-9A-F]+) missing", l)
    if m:
        name, size, cp = m.groups(); check(int(cp, 16) not in fonts[name].getBestCmap(), f"{name}: U+{cp} reported missing but the font has it"); continue
    m = re.match(r"FT glyph font=(\w+) size=(\d+) cp=([0-9A-F]+) gid=(\d+) linear=(-?\d+) w=(\d+) h=(\d+) left=(-?\d+) top=(-?\d+) adv=(-?\d+) crc=([0-9A-F]+)", l)
    if m:
        name, size, cp, gid, lin, w, h, left, top, adv, crc = m.groups(); size = int(size); f = fonts[name]; cp = int(cp, 16)
        cmap = f.getBestCmap(); gname = cmap.get(cp)
        check(gname is not None and f.getGlyphID(gname) == int(gid), f"{name} U+{cp:04X}: glyph id {gid}")
        if gname is None: continue
        upem = f["head"].unitsPerEm; advance = f["hmtx"][gname][0]
        want = advance * size / upem * 65536
        check(abs(int(lin) - want) <= 2, f"{name} U+{cp:04X} @{size}: unhinted advance {int(lin)/65536:.4f} vs font {want/65536:.4f}")
        g = f["glyf"][gname]
        if g.numberOfContours != 0 and hasattr(g, "xMin"):
            bw, bh = (g.xMax - g.xMin) * size / upem, (g.yMax - g.yMin) * size / upem
            check(abs(int(w) - bw) <= 2.5 and abs(int(h) - bh) <= 2.5, f"{name} U+{cp:04X} @{size}: bitmap {w}x{h} vs outline box {bw:.1f}x{bh:.1f}")
            check(abs(int(top) - g.yMax * size / upem) <= 1.5, f"{name} U+{cp:04X} @{size}: bitmap top {top} vs {g.yMax * size / upem:.1f}")
            check(abs(int(adv) - advance * size / upem) <= 1.0, f"{name} U+{cp:04X} @{size}: hinted advance {adv} vs {advance * size / upem:.1f}")
        continue
check(any(l.startswith("FT text width=") for l in guest), "text drawing line present")
check(any("FONTTEST DONE fail=0" in l for l in open(sys.argv[1], errors="replace")), "app finished without failures")
if len(sys.argv) > 2:
    host = ft_lines(sys.argv[2])
    check(guest == host, "guest output is identical to the host build of the same code (%d lines)" % len(host))
    if guest != host:
        for a, b in zip(guest, host):
            if a != b: print("  guest:", a, "\n  host :", b); break
print(f"font check: {checks} checks, {fails} failed")
sys.exit(1 if fails else 0)
