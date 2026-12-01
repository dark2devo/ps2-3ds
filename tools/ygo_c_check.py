#!/usr/bin/env python3
r"""Check the 3DS app's C disc readers against the Python tools.

Builds tools/ygo_c_check.c with ygo3ds/source/ygo_disc.c, ygo_tex.c and
ygo_adpcm.c using the host's cc, runs it on the local disc copy
(PS2 Files/YGO-CMC, or $YGO_DISC) and compares:

  * every container's offset table with ygo_disc.Disc.offsets();
  * every D_SYS.BIN entry's pack split with ygo_disc.unpack();
  * Q_/q_ sheets decoded to RGBA, byte for byte, with ygo_tex.decode()
    (D_SYS 24 and 112 keyed, which the title screen and menu use, plus
    25 keyed, 24 unkeyed and 59);
  * D_AUDIO entry 0's loop points and its first AUDIO_BLOCKS stereo
    blocks of samples with ygo_audio.

With --frames DIR it also renders the title screen and main menu with
ygo3ds/source/ygo_ui.c, as the 3DS app draws them, to DIR/*.png.

    python3 -I tools/ygo_c_check.py [--frames DIR]
Exit status 0 when everything matches.
"""
import argparse
import os
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import ygo_audio  # noqa: E402
import ygo_disc  # noqa: E402
import ygo_tex  # noqa: E402

SRC = os.path.join(os.path.dirname(HERE), "ygo3ds", "source")
TEX = [("D_SYS.BIN", 24, 1), ("D_SYS.BIN", 112, 1), ("D_SYS.BIN", 25, 1),
       ("D_SYS.BIN", 24, 0), ("D_SYS.BIN", 59, 0)]
AUDIO_BLOCKS = 20000


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--frames", help="write the UI's frames here as PNG")
    a = ap.parse_args()
    disc = ygo_disc.Disc()
    root = disc.root.rstrip("/") + "/"
    fails = 0
    with tempfile.TemporaryDirectory() as tmp:
        exe = os.path.join(tmp, "ygo_c_check")
        subprocess.check_call(
            [os.environ.get("CC", "cc"), "-O2", "-Wall", "-Wextra",
             "-I", SRC, "-o", exe, os.path.join(HERE, "ygo_c_check.c")] +
            [os.path.join(SRC, f) for f in
             ("ygo_disc.c", "ygo_tex.c", "ygo_adpcm.c", "ygo_ui.c")] +
            ["-lm"])

        def run(*args):
            return subprocess.check_output([exe, root] + [str(a) for a in args],
                                           text=True)

        for name in disc.containers():
            c = [int(x) for x in run("offsets", name).split()]
            ok = c == disc.offsets(name)
            fails += not ok
            print("offsets  %-13s %5d entries  %s" % (name, len(c) - 1,
                                                      "ok" if ok else "MISMATCH"))

        bad = 0
        entries = [i for i, _, s in disc.entries("D_SYS.BIN") if s]
        for i in entries:
            b = disc.read("D_SYS.BIN", i)
            py = ygo_disc.unpack(b) or []
            py = [(o, len(sb)) for o, sb in py]
            c = [tuple(int(x) for x in ln.split())
                 for ln in run("unpack", "D_SYS.BIN", i).splitlines()]
            bad += c != py
        fails += bad
        print("unpack   D_SYS.BIN     %d entries  %s" % (
            len(entries), "ok" if not bad else "%d MISMATCH" % bad))

        for name, entry, key in TEX:
            out = os.path.join(tmp, "%s_%d_%d" % (name, entry, key))
            os.makedirs(out)
            lines = run("tex", name, entry, key, out).splitlines()
            b = disc.read(name, entry)
            py = list(ygo_tex.decode(b, bool(key)))
            bad = len(lines) != len(py)
            px = 0
            for ln, (_, w, h, rgba) in zip(lines, py):
                i, cw, ch = (int(x) for x in ln.split())
                with open(os.path.join(out, "%03d.rgba" % i), "rb") as f:
                    c = f.read()
                if (cw, ch) != (w, h) or c != rgba:
                    bad += 1
                px += w * h
            fails += bad
            print("tex      %s %3d key=%d  %2d image(s), %7d px  %s" % (
                name, entry, key, len(py), px,
                "ok" if not bad else "%d MISMATCH" % bad))

        data = disc.read("D_AUDIO.BIN", 0)
        raw = os.path.join(tmp, "a.raw")
        frames = AUDIO_BLOCKS * 28
        loop, end, blocks, has_loop = (
            int(x) for x in run("audio", 0, frames, raw).split())
        ps, pe = ygo_audio.loop_points(data)
        pblocks = len(ygo_audio.trim(data)) // 32
        want = (ps // 28 if ps is not None else 0,
                min(pe // 28, pblocks) if pe is not None else pblocks,
                pblocks, int(ps is not None))
        ok = (loop, end, blocks, has_loop) == want
        fails += not ok
        print("audio    D_AUDIO.BIN 0  loop block %d, end %d of %d  %s" % (
            loop, end, blocks, "ok" if ok else "MISMATCH, python %r" % (want,)))
        n = min(AUDIO_BLOCKS, end)
        chans = [ygo_audio.decode_mono(bytes(c))[0]
                 for c in ygo_audio.split(data[:n * 32])]
        py = struct.pack("<%dh" % (2 * len(chans[0])),
                         *[s for pair in zip(*chans) for s in pair])
        with open(raw, "rb") as f:
            c = f.read()[:len(py)]
        ok = c == py
        fails += not ok
        print("audio    D_AUDIO.BIN 0  %d stereo frames  %s" % (
            len(chans[0]), "ok" if ok else "MISMATCH"))
        if a.frames:
            os.makedirs(a.frames, exist_ok=True)
            for ln in run("ui", tmp).splitlines():
                with open(os.path.join(tmp, ln + ".rgb"), "rb") as f:
                    rgb = f.read()
                rgba = b"".join(rgb[i:i + 3] + b"\xff"
                                for i in range(0, len(rgb), 3))
                path = os.path.join(a.frames, ln + ".png")
                ygo_tex.png(path, 400, 240, rgba)
                print("frame    %s" % path)
    print("all match" if not fails else "%d check(s) failed" % fails)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
