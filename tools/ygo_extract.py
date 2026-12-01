#!/usr/bin/env python3
r"""List and extract the D_*.BIN containers of Yu-Gi-Oh! CMC (SLUS-20940).

The tables of contents come from the ELF (see ygo_disc.py and
docs/ygo/formats.md); entries have no names on disc, so they are named by
index. Nothing on this disc is compressed. With --split, "pack" entries
(a self-relative offset table, see ygo_disc.unpack) are also written out
sub-file by sub-file, recursively, as <index>_<sub>[_<sub>...].<ext>.

    python3 -I tools/ygo_extract.py --list                    # every container
    python3 -I tools/ygo_extract.py --list D_SYS.BIN          # one container
    python3 -I tools/ygo_extract.py D_SYS.BIN                 # extract it all
    python3 -I tools/ygo_extract.py D_SYS.BIN -e 24 -e 25     # some entries
    python3 -I tools/ygo_extract.py --all --split             # everything

Output goes to extracted-ygo/<CONTAINER>/ (git-ignored), with a
summary.csv per run: container, index, offset, size, type, leaves.
"""
import argparse
import collections
import csv
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ygo_disc  # noqa: E402

EXT = {
    "qtex8": "q8", "qtex4": "q4", "igb": "igb", "tim2": "tm2", "vag": "vag",
    "ps-adpcm": "adpcm", "sony-hd": "hdbd", "ps2-ico": "ico", "zeros": "bin",
    "unknown": "bin", "pack": "pak",
}
# Whole-container overrides: every D_AUDIO entry is a stereo ADPCM track.
CONTAINER_TYPE = {"D_AUDIO.BIN": "bgm-adpcm"}


def kind(name, b):
    if name in CONTAINER_TYPE and b:
        return CONTAINER_TYPE[name]
    t = ygo_disc.guess_type(b)
    if t != "igb" and t not in ("qtex8", "qtex4", "ps2-ico") and \
            ygo_disc.unpack(b):
        return "pack"
    return t


def ext(t):
    if t.startswith("igb@"):
        return "igbx"
    return EXT.get(t, "bin" if t != "bgm-adpcm" else "adpcm")


def leaves_summary(b):
    c = collections.Counter(ygo_disc.guess_type(lb)
                            for _, lb in ygo_disc.walk(b))
    return " ".join("%s:%d" % kv for kv in sorted(c.items()))


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("containers", nargs="*", help="e.g. D_SYS.BIN")
    ap.add_argument("--all", action="store_true", help="every container")
    ap.add_argument("--list", action="store_true", help="list, do not write")
    ap.add_argument("-e", "--entry", type=int, action="append",
                    help="only these entry indices (repeatable)")
    ap.add_argument("--split", action="store_true",
                    help="also write each pack's sub-files")
    ap.add_argument("-o", "--out", default="extracted-ygo")
    a = ap.parse_args()
    disc = ygo_disc.Disc()
    names = disc.containers() if (a.all or (a.list and not a.containers)) \
        else a.containers
    if not names:
        ap.error("name a container, or give --all / --list")
    rows = []
    for name in names:
        ents = disc.entries(name)
        if a.list:
            used = sum(1 for e in ents if e[2])
            print("%s  %d slots, %d used" % (name, len(ents), used))
        path = os.path.join(disc.root, name)
        outdir = os.path.join(a.out, name)
        with open(path, "rb") as f:
            for i, off, size in ents:
                if a.entry and i not in a.entry:
                    continue
                if not size:
                    rows.append((name, i, off, 0, "empty", ""))
                    continue
                f.seek(off)
                b = f.read(size)
                t = kind(name, b)
                leaves = leaves_summary(b) if t == "pack" else ""
                rows.append((name, i, off, size, t, leaves))
                if a.list:
                    print("  %5d  0x%08x  0x%08x  %-10s %s" % (
                        i, off, size, t, leaves))
                    continue
                os.makedirs(outdir, exist_ok=True)
                with open(os.path.join(outdir, "%04d.%s" % (i, ext(t))),
                          "wb") as o:
                    o.write(b)
                if a.split and t == "pack":
                    for sub, lb in ygo_disc.walk(b):
                        lt = ygo_disc.guess_type(lb)
                        fn = "%04d_%s.%s" % (i, "_".join(map(str, sub)), ext(lt))
                        with open(os.path.join(outdir, fn), "wb") as o:
                            o.write(lb)
    if not a.list:
        os.makedirs(a.out, exist_ok=True)
        csv_path = os.path.join(a.out, "summary.csv")
        with open(csv_path, "w", newline="") as f:
            w = csv.writer(f)
            w.writerow(["container", "index", "offset", "size", "type", "leaves"])
            for r in rows:
                w.writerow([r[0], r[1], "0x%x" % r[2], r[3], r[4], r[5]])
        print("%d entries -> %s (summary %s)" % (
            sum(1 for r in rows if r[3]), a.out, csv_path))


if __name__ == "__main__":
    main()
