#!/usr/bin/env python3
"""Puts Yu-Gi-Oh! Capsule Monster Coliseum's disc files on an SD card.

The 3DS app (ygo3ds/) reads the disc's root files from sdmc:/YGOCMC/.
This copies them there from a folder holding the disc's files (default
"PS2 Files/YGO-CMC"), or straight out of the disc's .iso with bsdtar. A
file already on the card with the same size and modification time is
skipped, so running it again only copies what changed.

Usage:
  ygo_make_card.py --card E:/              copy from "PS2 Files/YGO-CMC"
  ygo_make_card.py --disc game.iso --card /mnt/e
  ygo_make_card.py --card sdcard --dry-run  list what would be copied

Python 3.8+, standard library only (bsdtar for an .iso).
"""

import argparse
import os
import shutil
import subprocess
import sys
import tempfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_DISC = os.path.join(REPO, "PS2 Files", "YGO-CMC")
CARD_DIR = "YGOCMC"

# What the app checks for at boot (ygo3ds/source/main.c's kRequired).
REQUIRED = (
    "SLUS_209.40", "D_MOJI.BIN", "D_MESS.BIN", "D_SCE.BIN", "D_MAP.BIN",
    "D_EFF.BIN", "D_CAM.BIN", "D_FACE.BIN", "D_CHAR.BIN", "D_SYS.BIN",
    "D_AUDIO.BIN", "D_SE.BIN", "D_MAPUNI.BIN", "D_MODEL.BIN",
    "D_BTTDAT.BIN", "D_ANM.BIN", "D_BTTUNI.BIN", "D_BTTFAC.BIN",
    "VOICE.BIN",
)


def walk(root):
    """Every file under root, as paths relative to it, sorted."""
    out = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        for name in sorted(filenames):
            full = os.path.join(dirpath, name)
            out.append(os.path.relpath(full, root))
    return out


def unchanged(src, dst):
    """True when dst has src's size and modification time (to the second;
    FAT keeps two-second times, so within two seconds)."""
    try:
        s, d = os.stat(src), os.stat(dst)
    except OSError:
        return False
    return s.st_size == d.st_size and abs(s.st_mtime - d.st_mtime) < 2.0


def copy_tree(src_root, dst_root, dry_run):
    files = walk(src_root)
    missing = [f for f in REQUIRED if f not in files]
    if missing:
        print("error: %s is not the disc's root; missing %s"
              % (src_root, ", ".join(missing)), file=sys.stderr)
        return 1
    copied = skipped = 0
    total = 0
    for rel in files:
        src = os.path.join(src_root, rel)
        dst = os.path.join(dst_root, rel)
        size = os.path.getsize(src)
        if unchanged(src, dst):
            skipped += 1
            continue
        print("%s %s (%d bytes)" % ("would copy" if dry_run else "copy",
                                    rel.replace(os.sep, "/"), size))
        copied += 1
        total += size
        if dry_run:
            continue
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        tmp = dst + ".part"
        shutil.copyfile(src, tmp)
        shutil.copystat(src, tmp)
        os.replace(tmp, dst)
    print("%s %d file(s), %.1f MB; %d unchanged, skipped; card folder %s"
          % ("would copy" if dry_run else "copied", copied, total / 1e6,
             skipped, dst_root))
    return 0


def extract_iso(iso, into):
    """The .iso's files into the directory into, with their times kept."""
    if shutil.which("bsdtar") is None:
        print("error: reading an .iso needs bsdtar (libarchive-tools)",
              file=sys.stderr)
        return False
    r = subprocess.run(["bsdtar", "-x", "-f", iso, "-C", into])
    return r.returncode == 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--disc", default=DEFAULT_DISC,
                    help="folder with the disc's root files, or the disc's "
                         ".iso (default: %(default)s)")
    ap.add_argument("--card", required=True,
                    help="the SD card's root; files go to <card>/%s/"
                         % CARD_DIR)
    ap.add_argument("--dry-run", action="store_true",
                    help="list what would be copied, copy nothing")
    args = ap.parse_args(argv)

    dst_root = os.path.join(args.card, CARD_DIR)
    if os.path.isdir(args.disc):
        return copy_tree(args.disc, dst_root, args.dry_run)
    if os.path.isfile(args.disc) and args.disc.lower().endswith(".iso"):
        if args.dry_run:
            # Listing needs no extraction (about 2 GB).
            if shutil.which("bsdtar") is None:
                print("error: reading an .iso needs bsdtar", file=sys.stderr)
                return 1
            r = subprocess.run(["bsdtar", "-t", "-f", args.disc])
            print("would extract the above into %s" % dst_root)
            return r.returncode
        # The disc goes to a temporary directory first (it needs about
        # 2 GB free there), then onto the card file by file.
        with tempfile.TemporaryDirectory(prefix="ygo_iso_") as tmp:
            print("extracting %s" % args.disc)
            if not extract_iso(args.disc, tmp):
                print("error: bsdtar could not read %s" % args.disc,
                      file=sys.stderr)
                return 1
            return copy_tree(tmp, dst_root, args.dry_run)
    print("error: %s is neither a folder nor an .iso" % args.disc,
          file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main())
