#!/usr/bin/env python3
# Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
# Draws the app icon (macOS iconset PNGs). Requires: pip install cairocffi pillow
import math, os, sys
import cairocffi as cairo
from PIL import Image

OUT = sys.argv[1] if len(sys.argv) > 1 else "app/Resources/AppIcon.iconset"
S = 1024

def rrect(ctx, x, y, w, h, r):
    ctx.new_sub_path()
    ctx.arc(x + w - r, y + r, r, -math.pi / 2, 0)
    ctx.arc(x + w - r, y + h - r, r, 0, math.pi / 2)
    ctx.arc(x + r, y + h - r, r, math.pi / 2, math.pi)
    ctx.arc(x + r, y + r, r, math.pi, 3 * math.pi / 2)
    ctx.close_path()

surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, S, S)
c = cairo.Context(surf)

# Background tile (macOS grid: 824 px square, 100 px margin).
m, w, r = 100, 824, 186
c.save()
c.set_source_rgba(0, 0, 0, 0.28)
rrect(c, m, m + 14, w, w, r)
c.fill()
c.restore()
g = cairo.LinearGradient(0, m, 0, m + w)
g.add_color_stop_rgb(0, 0.27, 0.86, 0.55)
g.add_color_stop_rgb(1, 0.07, 0.55, 0.33)
rrect(c, m, m, w, w, r)
c.set_source(g)
c.fill()

# Phone.
pw, ph = 360, 600
px, py = (S - pw) / 2, 200
c.set_source_rgba(0, 0, 0, 0.22)
rrect(c, px + 8, py + 18, pw, ph, 62)
c.fill()
c.set_source_rgb(1, 1, 1)
rrect(c, px, py, pw, ph, 62)
c.fill()
sx, sy, sw, sh = px + 26, py + 60, pw - 52, ph - 120
sg = cairo.LinearGradient(0, sy, 0, sy + sh)
sg.add_color_stop_rgb(0, 0.10, 0.20, 0.17)
sg.add_color_stop_rgb(1, 0.05, 0.12, 0.10)
rrect(c, sx, sy, sw, sh, 26)
c.set_source(sg)
c.fill()
c.set_source_rgb(0.85, 0.88, 0.87)
rrect(c, S / 2 - 40, py + 26, 80, 14, 7)
c.fill()

# Folder on the screen.
fx, fy, fw, fh = S / 2 - 100, sy + sh / 2 - 70, 200, 150
c.set_source_rgb(0.30, 0.86, 0.56)
rrect(c, fx, fy, 90, 50, 14)
c.fill()
rrect(c, fx, fy + 24, fw, fh - 24, 18)
c.fill()
c.set_source_rgb(0.42, 0.93, 0.66)
rrect(c, fx, fy + 44, fw, fh - 44, 18)
c.fill()

# Cable to the bottom edge (plugged in).
c.set_source_rgb(1, 1, 1)
rrect(c, S / 2 - 38, py + ph - 6, 76, 46, 10)
c.fill()
c.set_line_width(22)
c.set_line_cap(cairo.LINE_CAP_ROUND)
c.move_to(S / 2, py + ph + 40)
c.line_to(S / 2, m + w - 36)
c.stroke()

os.makedirs(OUT, exist_ok=True)
master = os.path.join(OUT, "_master.png")
surf.write_to_png(master)
img = Image.open(master).convert("RGBA")
for base in (16, 32, 128, 256, 512):
    for scale in (1, 2):
        px_ = base * scale
        name = f"icon_{base}x{base}{'@2x' if scale == 2 else ''}.png"
        img.resize((px_, px_), Image.LANCZOS).save(os.path.join(OUT, name))
os.remove(master)
print("iconset written to", OUT)
