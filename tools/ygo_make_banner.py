#!/usr/bin/env python3
r"""Build the Yu-Gi-Oh! CMC port's HOME Menu banner, banner sound and icon
from the disc's own files.

    banner.png  256x128  the title logo (D_SYS.BIN entry 24, keyed), cut to
                         its lettering (the copyright line below is left
                         out) and fitted over a dark purple vignette
    banner.wav  3 s      the start of D_AUDIO.BIN track 0's loop (the best
                         title-music candidate, see docs/ygo/formats.md),
                         stereo 16-bit 32000 Hz with a fade-out, as
                         bannertool takes it
    icon.png    48x48    the Millennium Puzzle's eye, the bottom-left
                         quarter of the memory-card icon's texture
                         (D_SYS.BIN entry 31)

They are made from the disc, so they are not committed: the output folder,
ygo3ds/meta/ygo, is in .gitignore, and ygo3ds/Makefile uses the original
placeholders in ygo3ds/meta when it is missing. tools/build_ygo_cia.sh runs
this first.

Usage:
    python3 -I tools/ygo_make_banner.py [--out ygo3ds/meta/ygo]
"""
import argparse
import math
import os
import struct
import sys
import wave

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ygo_audio  # noqa: E402
import ygo_disc  # noqa: E402
import ygo_tex  # noqa: E402

LOGO_ENTRY = 24
ICON_ENTRY = 31
MUSIC_ENTRY = 0
BANNER_W, BANNER_H = 256, 128
ICON_SIZE = 48
WAV_RATE = 32000
WAV_SECONDS = 3.0
FADE_SECONDS = 0.6


class Image:
    """RGBA, straight alpha, as floats 0..1 per channel."""

    def __init__(self, w, h, px=None):
        self.w, self.h = w, h
        self.px = px if px is not None else [(0.0, 0.0, 0.0, 0.0)] * (w * h)

    @classmethod
    def from_rgba(cls, w, h, data):
        px = [(data[i] / 255, data[i + 1] / 255, data[i + 2] / 255,
               data[i + 3] / 255) for i in range(0, w * h * 4, 4)]
        return cls(w, h, px)

    def crop(self, x0, y0, x1, y1):
        px = []
        for y in range(y0, y1):
            px.extend(self.px[y * self.w + x0:y * self.w + x1])
        return Image(x1 - x0, y1 - y0, px)

    def bbox(self, limit_h=None):
        """Bounds of the pixels that aren't clear, above row limit_h."""
        h = self.h if limit_h is None else limit_h
        xs, ys = [], []
        for y in range(h):
            row = self.px[y * self.w:(y + 1) * self.w]
            for x, p in enumerate(row):
                if p[3] > 0:
                    xs.append(x)
                    ys.append(y)
        return min(xs), min(ys), max(xs) + 1, max(ys) + 1

    def resize(self, w, h):
        """Box filter over premultiplied colour, so keyed edges stay clean."""
        out = []
        sx, sy = self.w / w, self.h / h
        for oy in range(h):
            y0, y1 = oy * sy, (oy + 1) * sy
            for ox in range(w):
                x0, x1 = ox * sx, (ox + 1) * sx
                r = g = b = a = wsum = 0.0
                for y in range(int(y0), min(self.h, math.ceil(y1))):
                    wy = min(y + 1, y1) - max(y, y0)
                    for x in range(int(x0), min(self.w, math.ceil(x1))):
                        wt = wy * (min(x + 1, x1) - max(x, x0))
                        pr, pg, pb, pa = self.px[y * self.w + x]
                        r += pr * pa * wt
                        g += pg * pa * wt
                        b += pb * pa * wt
                        a += pa * wt
                        wsum += wt
                if a > 0:
                    out.append((r / a, g / a, b / a, a / wsum))
                else:
                    out.append((0.0, 0.0, 0.0, 0.0))
        return Image(w, h, out)

    def paste(self, other, ox, oy):
        """Draw other over self at (ox, oy), alpha over."""
        for y in range(other.h):
            for x in range(other.w):
                tx, ty = ox + x, oy + y
                if not (0 <= tx < self.w and 0 <= ty < self.h):
                    continue
                sr, sg, sb, sa = other.px[y * other.w + x]
                dr, dg, db, da = self.px[ty * self.w + tx]
                oa = sa + da * (1 - sa)
                if oa == 0:
                    continue
                self.px[ty * self.w + tx] = (
                    (sr * sa + dr * da * (1 - sa)) / oa,
                    (sg * sa + dg * da * (1 - sa)) / oa,
                    (sb * sa + db * da * (1 - sa)) / oa, oa)

    def to_rgba(self):
        out = bytearray()
        for p in self.px:
            out.extend(max(0, min(255, round(c * 255))) for c in p)
        return bytes(out)


def vignette(w, h):
    """Deep purple in the middle, near black at the edges."""
    px = []
    for y in range(h):
        for x in range(w):
            dx = (x + 0.5 - w / 2) / (w / 2)
            dy = (y + 0.5 - h / 2) / (h / 2)
            t = min(1.0, math.sqrt(dx * dx + dy * dy) / 1.25)
            k = 1 - t * t
            px.append((0.03 + 0.17 * k, 0.01 + 0.04 * k, 0.06 + 0.24 * k, 1.0))
    return Image(w, h, px)


def make_banner(disc):
    _, w, h, data = next(ygo_tex.decode(disc.read("D_SYS.BIN", LOGO_ENTRY),
                                        key=True))
    logo = Image.from_rgba(w, h, data)
    # The copyright line sits under a clear band below the lettering, about
    # two thirds of the way down; the lettering ends above it.
    x0, y0, x1, y1 = logo.bbox(limit_h=h * 3 // 4)
    logo = logo.crop(x0, y0, x1, y1)
    margin = 4
    s = min((BANNER_W - 2 * margin) / logo.w, (BANNER_H - 2 * margin) / logo.h)
    lw, lh = max(1, round(logo.w * s)), max(1, round(logo.h * s))
    small = logo.resize(lw, lh)
    out = vignette(BANNER_W, BANNER_H)
    out.paste(small, (BANNER_W - lw) // 2, (BANNER_H - lh) // 2)
    return out


def make_icon(disc):
    # A pack of three identical yugiN.ico files; the first will do.
    _, ico = ygo_disc.unpack(disc.read("D_SYS.BIN", ICON_ENTRY))[0]
    w, h, data = ygo_tex.decode_ico(ico)
    tex = Image.from_rgba(w, h, data)
    eye = tex.crop(0, h // 2, w // 2, h)
    return eye.resize(ICON_SIZE, ICON_SIZE)


def make_wav(disc, path):
    data = disc.read("D_AUDIO.BIN", MUSIC_ENTRY)
    chans = ygo_audio.decode(data)
    start, _ = ygo_audio.loop_points(data)
    start = start or 0
    n_out = int(WAV_SECONDS * WAV_RATE)
    step = ygo_audio.RATE / WAV_RATE
    fade = int(FADE_SECONDS * WAV_RATE)
    frames = bytearray()
    for i in range(n_out):
        pos = start + i * step
        j = int(pos)
        f = pos - j
        gain = min(1.0, (n_out - i) / fade)
        for c in chans:
            a = c[min(j, len(c) - 1)]
            b = c[min(j + 1, len(c) - 1)]
            v = round((a + (b - a) * f) * gain)
            frames += struct.pack("<h", max(-32768, min(32767, v)))
    with wave.open(path, "wb") as w:
        w.setnchannels(len(chans))
        w.setsampwidth(2)
        w.setframerate(WAV_RATE)
        w.writeframes(bytes(frames))


def main():
    here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", default=os.path.join(here, "ygo3ds", "meta", "ygo"))
    a = ap.parse_args()
    try:
        disc = ygo_disc.Disc()
    except (OSError, ValueError) as e:
        sys.exit("ygo_make_banner: no disc files (%s); the placeholders stay" % e)
    os.makedirs(a.out, exist_ok=True)
    banner = make_banner(disc)
    ygo_tex.png(os.path.join(a.out, "banner.png"), banner.w, banner.h,
                banner.to_rgba())
    icon = make_icon(disc)
    ygo_tex.png(os.path.join(a.out, "icon.png"), icon.w, icon.h, icon.to_rgba())
    make_wav(disc, os.path.join(a.out, "banner.wav"))
    print("wrote banner.png, icon.png and banner.wav into %s" % a.out)


if __name__ == "__main__":
    main()
