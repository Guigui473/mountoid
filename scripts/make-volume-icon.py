#!/usr/bin/env python3
# Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
# Draws the icon of the phone's volume on the desktop and in Finder
# (macOS iconset PNGs). Requires: pip install cairocffi pillow
import math, os, sys
import cairocffi as cairo
from PIL import Image

OUT = sys.argv[1] if len(sys.argv) > 1 else "app/Resources/VolumeIcon.iconset"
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

# Phone body, upright, filling the height like a drive icon.
pw, ph, pr = 500, 900, 92
px, py = (S - pw) / 2, (S - ph) / 2
for i, a in enumerate((0.10, 0.08, 0.06)):        # soft shadow
    c.set_source_rgba(0, 0, 0, a)
    rrect(c, px - 4 - i * 4, py + 14 + i * 6, pw + 8 + i * 8, ph + 4, pr + i * 4)
    c.fill()
body = cairo.LinearGradient(px, 0, px + pw, 0)
body.add_color_stop_rgb(0, 0.20, 0.22, 0.24)
body.add_color_stop_rgb(0.5, 0.33, 0.35, 0.38)
body.add_color_stop_rgb(1, 0.18, 0.20, 0.22)
rrect(c, px, py, pw, ph, pr)
c.set_source(body)
c.fill()
c.set_line_width(6)
c.set_source_rgba(1, 1, 1, 0.18)
rrect(c, px + 3, py + 3, pw - 6, ph - 6, pr - 3)
c.stroke()

# Screen.
sx, sy, sw, sh = px + 26, py + 26, pw - 52, ph - 52
screen = cairo.LinearGradient(0, sy, 0, sy + sh)
screen.add_color_stop_rgb(0, 0.16, 0.62, 0.42)
screen.add_color_stop_rgb(1, 0.05, 0.30, 0.22)
rrect(c, sx, sy, sw, sh, pr - 26)
c.set_source(screen)
c.fill()
# Camera punch hole.
c.set_source_rgb(0.05, 0.06, 0.07)
c.arc(S / 2, sy + 44, 16, 0, 2 * math.pi)
c.fill()

# Folder on the screen.
fw, fh = 300, 230
fx, fy = (S - fw) / 2, sy + sh / 2 - fh / 2 - 10
c.set_source_rgb(0.62, 0.92, 0.75)
rrect(c, fx, fy, 130, 70, 20)
c.fill()
rrect(c, fx, fy + 36, fw, fh - 36, 26)
c.fill()
c.set_source_rgb(0.86, 0.98, 0.91)
rrect(c, fx, fy + 66, fw, fh - 66, 26)
c.fill()

# USB-C plug at the bottom edge.
c.set_source_rgb(0.80, 0.82, 0.84)
rrect(c, S / 2 - 56, py + ph - 8, 112, 40, 12)
c.fill()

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
