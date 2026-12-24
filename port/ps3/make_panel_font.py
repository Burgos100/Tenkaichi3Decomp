#!/usr/bin/env python3
"""Builds ps3panel_font.h: the letters and the round shapes of the panel (ps3panel.c), as a texture of coverage, four
bits a texel. The letters are DejaVu Sans Condensed's (port/third_party/fonts/dejavu, with its licence)."""
import os
from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
W, H, SIZE, LINE = 512, 128, 20, 25  # ps3panel.h PANEL_W, PANEL_H
MORE = "áéíóúñÁÉÍÓÚÑ✕○△"
font = ImageFont.truetype(os.path.join(HERE, "..", "third_party", "fonts", "dejavu", "DejaVuSansCondensed.ttf"), SIZE)
img = Image.new("L", (W, H))
d = ImageDraw.Draw(img)
glyphs, x, y = [], 0, 0
for c in [chr(i) for i in range(32, 127)] + list(MORE):
    advance = round(font.getlength(c))
    if x + advance + 3 > W:
        x, y = 0, y + LINE
    d.text((x + 1, y + 19), c, 255, font, "ls")
    glyphs.append((x, y, advance))
    x += advance + 3
y += LINE
x = 0
shapes = {}


def shape(name, w, h, draw):
    """draw(d, s): in a picture s times as large."""
    global x
    big = Image.new("L", (w * 8, h * 8))
    draw(ImageDraw.Draw(big), 8)
    img.paste(big.resize((w, h), Image.BOX), (x, y))
    shapes[name] = (x, y)
    x += w + 2


def disc(r):
    return lambda d, s: d.ellipse((0, 0, 2 * r * s - 1, 2 * r * s - 1), 255)


shape("WHITE", 4, 4, lambda d, s: d.rectangle((0, 0, 4 * s, 4 * s), 255))
shape("DISC10", 20, 20, disc(10))
shape("DISC6", 12, 12, disc(6))
shape("RING8", 16, 16, lambda d, s: d.ellipse((0, 0, 16 * s - 1, 16 * s - 1), 0, 255, 2 * s))
shape("CHECK", 20, 20, lambda d, s: d.line([(3 * s, 10.5 * s), (8 * s, 15.5 * s), (17 * s, 5 * s)], 255, 3 * s, "curve"))
shape("ARROW", 12, 8, lambda d, s: d.polygon([(0, s // 2), (12 * s, s // 2), (6 * s, 7.5 * s)], 255))
assert y + 20 <= H and x <= W
data = "".join("%X" % ((v + 8) // 17) for v in img.tobytes())
with open(os.path.join(HERE, "ps3panel_font.h"), "w", newline="\n") as f:
    f.write("/* Made by make_panel_font.py: DejaVu Sans Condensed at %d pixels (port/third_party/fonts/dejavu/LICENSE). */\n" % SIZE)
    f.write("enum { FONT_LINE = %d };\n" % LINE)
    f.write("enum { %s };\n" % ", ".join("%s = %d << 16 | %d" % (n, *p) for n, p in shapes.items()))
    f.write("static const uint16_t kMore[] = {%s}; /* after the 95 of ASCII */\n" % ", ".join("0x%X" % ord(c) for c in MORE))
    f.write("static const struct { uint16_t x; uint8_t y, w; } kGlyph[] = {\n")
    for i in range(0, len(glyphs), 10):
        f.write("    " + " ".join("{%d, %d, %d}," % g for g in glyphs[i:i + 10]) + "\n")
    f.write("};\nstatic const char kFont[] =\n")
    f.write("\n".join('    "%s"' % data[i:i + 128] for i in range(0, len(data), 128)) + ";\n")
