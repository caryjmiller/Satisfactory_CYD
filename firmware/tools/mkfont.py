# Regenerates the Rajdhani*.h font headers in ../include/fonts.
# Needs Pillow and "Rajdhani-SemiBold.ttf" from
# https://github.com/google/fonts/tree/main/ofl/rajdhani saved next to this
# script. Only needed if you want different sizes.
#     python mkfont.py
import sys
from PIL import ImageFont
def convert(ttf, weight, size, name, out, track=1, chars=range(0x20, 0x7F)):
    f = ImageFont.truetype(ttf, size)
    if weight: f.set_variation_by_name(weight)
    bits = []; glyphs = []
    for code in chars:
        ch = chr(code); adv = round(f.getlength(ch)) + track
        mask, (ox, oy) = f.getmask2(ch, mode="1", anchor="ls")
        if ox < 0: adv -= ox; ox = 0                # no glyph may reach back into the previous one
        w, h = mask.size; adv = max(adv, ox + w + 1)
        dummy = 0; off = len(bits) // 8 if len(bits) % 8 == 0 else None
        while len(bits) % 8: bits.append(0)
        off = len(bits) // 8
        px = [mask.getpixel((x, y)) for y in range(h) for x in range(w)] if w and h else []
        bits += [1 if p else 0 for p in px]
        glyphs.append((off, w, h, adv, ox, oy))
    while len(bits) % 8: bits.append(0)
    by = [sum(bits[i + k] << (7 - k) for k in range(8)) for i in range(0, len(bits), 8)]
    asc, desc = f.getmetrics()
    with open(out, "w") as o:
        o.write(f"// {name}: Rajdhani SemiBold at {size} px, 1 bit per pixel, Adafruit GFX format.\n")
        o.write("// Rajdhani is Copyright (c) 2014 Indian Type Foundry, SIL Open Font License 1.1.\n")
        o.write("// See OFL.txt in this folder. Generated file: do not edit by hand.\n#pragma once\n\n")
        o.write(f"const uint8_t {name}Bitmaps[] PROGMEM = {{\n")
        for i in range(0, len(by), 16): o.write("  " + ", ".join(f"0x{b:02X}" for b in by[i:i+16]) + ",\n")
        o.write("};\n\n" + f"const GFXglyph {name}Glyphs[] PROGMEM = {{\n")
        for g, code in zip(glyphs, chars): o.write("  { %d, %d, %d, %d, %d, %d },\n" % g)
        o.write("};\n\n" + f"const GFXfont {name} PROGMEM = {{\n  (uint8_t *){name}Bitmaps,\n  (GFXglyph *){name}Glyphs,\n  0x{chars[0]:02X}, 0x{chars[-1]:02X}, {asc + desc} }};\n")
    capH = -glyphs[ord('H') - 0x20][5]
    print(name, "bytes", len(by), "cap height", capH, "max adv", max(g[3] for g in glyphs))
if __name__ == "__main__":
    import os
    here = os.path.dirname(os.path.abspath(__file__))
    d = os.path.join(here, "..", "include", "fonts") + os.sep
    for size in (16, 20, 28, 36):
        convert(os.path.join(here, "Rajdhani-SemiBold.ttf"), None, size, "Rajdhani%d" % size, d + "Rajdhani%d.h" % size, 0)
