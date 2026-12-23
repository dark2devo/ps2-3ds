#!/usr/bin/env python3
"""The Attributes' chart button's picture (platform/3ds-ygo/art/chart_button.jpg)
-> platform/3ds-ygo/chart_btn.h: the white round it taken away (near-white
reached from the edges), its gold frame in the dialog edge's colours,
cropped to the button and scaled to 28 and 18
pixels, RGB565 with an 8-bit alpha each.

usage: tools/ygo_button_art.py [in.jpg] [out.h]"""
import sys
from collections import deque
from PIL import Image

src = sys.argv[1] if len(sys.argv) > 1 else 'platform/3ds-ygo/art/chart_button.jpg'
out = sys.argv[2] if len(sys.argv) > 2 else 'platform/3ds-ygo/chart_btn.h'
im = Image.open(src).convert('RGBA')
w, h = im.size
px = im.load()
white = lambda p: min(p[0], p[1], p[2]) >= 225
seen = bytearray(w * h)
q = deque((x, y) for x in range(w) for y in (0, h - 1))
q.extend((x, y) for y in range(h) for x in (0, w - 1))
while q:
    x, y = q.popleft()
    if seen[y * w + x] or not white(px[x, y]):
        continue
    seen[y * w + x] = 1
    px[x, y] = (0, 0, 0, 0)
    for dx, dy in ((1, 0), (-1, 0), (0, 1), (0, -1)):
        if 0 <= x + dx < w and 0 <= y + dy < h and not seen[(y + dy) * w + x + dx]:
            q.append((x + dx, y + dy))
im = im.crop(im.getbbox())
# the gold frame (the outer band) in the game's dialog edge colours: its
# dark olive band to its grey-tan line, by brightness
fw, fh = im.size
band = 0.085 * min(fw, fh)
DARK, LIGHT = (32, 26, 6), (143, 140, 119)
fp = im.load()
for y in range(fh):
    for x in range(fw):
        R, G, B, A = fp[x, y]
        if not A or min(x, y, fw - 1 - x, fh - 1 - y) >= band:
            continue
        t = max(0.0, min(1.0, ((R + G + B) / 3 - 70) / 150)) ** 1.6
        fp[x, y] = tuple(round(DARK[k] + (LIGHT[k] - DARK[k]) * t) for k in range(3)) + (A,)
side = max(im.size)
sq = Image.new('RGBA', (side, side), (0, 0, 0, 0))
sq.paste(im, ((side - im.size[0]) // 2, (side - im.size[1]) // 2))
pre = Image.new('RGBA', sq.size)
# scale premultiplied, so the clear edge adds no white
r, g, b, a = sq.split()
from PIL import ImageChops
rgb = Image.merge('RGB', (ImageChops.multiply(r, a), ImageChops.multiply(g, a), ImageChops.multiply(b, a)))
lines = ['/* chart_btn.h -- made by tools/ygo_button_art.py from art/chart_button.jpg */',
         '#ifndef CHART_BTN_H', '#define CHART_BTN_H', '#include <stdint.h>']
for n in (28, 18):
    c = rgb.resize((n, n), Image.LANCZOS).load()
    al = a.resize((n, n), Image.LANCZOS).load()
    v565, va = [], []
    for y in range(n):
        for x in range(n):
            A = al[x, y]
            R, G, B = ((min(255, c[x, y][k] * 255 // A) if A else 0) for k in range(3))
            v565.append((R >> 3) << 11 | (G >> 2) << 5 | B >> 3)
            va.append(A)
    lines.append('static const uint16_t chart_btn%d_rgb[%d * %d] = {' % (n, n, n))
    for i in range(0, len(v565), 12):
        lines.append('    ' + ', '.join('0x%04x' % v for v in v565[i:i + 12]) + ',')
    lines.append('};')
    lines.append('static const uint8_t chart_btn%d_a[%d * %d] = {' % (n, n, n))
    for i in range(0, len(va), 16):
        lines.append('    ' + ', '.join('%d' % v for v in va[i:i + 16]) + ',')
    lines.append('};')
lines.append('#endif')
open(out, 'w').write('\n'.join(lines) + '\n')
print(out, 'from', src, 'crop', im.size)
