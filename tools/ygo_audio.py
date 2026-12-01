#!/usr/bin/env python3
r"""Decode Yu-Gi-Oh! CMC music (D_AUDIO.BIN) to WAV, stdlib only.

Every D_AUDIO.BIN entry is one headerless stereo track of raw SPU2 ADPCM
(PS-ADPCM, 16-byte frames of 28 samples). See docs/ygo/formats.md:

  * channels interleave every INTERLEAVE bytes, left first;
  * 44100 Hz: SNDCTLTX.IRX sets the stream voices' pitch to 0x0eb3
    (sceSdSetParam(..|SD_VP_PITCH, 3763) at 0x1918 of its .text);
  * every frame carries flag 2 (the SPU loops over its ring buffer); the
    track's loop start is the frame pair flagged 6, the end the pair
    flagged 3 -- --loop reports both.

    python3 -I tools/ygo_audio.py 0 -o out/            # entry 0 -> WAV
    python3 -I tools/ygo_audio.py --all -o out/
    python3 -I tools/ygo_audio.py --file x.bin -o out/ # an extracted entry
    python3 -I tools/ygo_audio.py 0 --stats            # duration, RMS, loop
"""
import argparse
import math
import os
import struct
import sys
import wave

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

RATE = 44100
CHANNELS = 2
INTERLEAVE = 0x10

COEF = ((0, 0), (60, 0), (115, -52), (98, -55), (122, -60))


def decode_mono(data, state=None):
    """PS-ADPCM bytes -> list of s16 samples. Returns (samples, state)."""
    s1, s2 = state or (0, 0)
    out = []
    ap = out.append
    for f in range(0, len(data) - 15, 16):
        hdr = data[f]
        shift = hdr & 15
        filt = hdr >> 4
        if filt > 4:
            filt = 0
        if shift > 12:
            shift = 9
        c1, c2 = COEF[filt]
        for i in range(2, 16):
            byte = data[f + i]
            for nib in (byte & 15, byte >> 4):
                if nib >= 8:
                    nib -= 16
                s = (nib << 12) >> shift
                s += (s1 * c1 + s2 * c2 + 32) >> 6
                if s > 32767:
                    s = 32767
                elif s < -32768:
                    s = -32768
                ap(s)
                s2, s1 = s1, s
    return out, (s1, s2)


def split(data, channels=CHANNELS, interleave=INTERLEAVE):
    chans = [bytearray() for _ in range(channels)]
    step = interleave * channels
    for blk in range(0, len(data) - step + 1, step):
        for c in range(channels):
            chans[c] += data[blk + c * interleave:blk + (c + 1) * interleave]
    return chans


def loop_points(data, channels=CHANNELS, interleave=INTERLEAVE):
    """(loop start sample, end sample) from the left channel's flags."""
    left = split(data, channels, interleave)[0]
    start = end = None
    for f in range(0, len(left), 16):
        fl = left[f + 1]
        if fl & 4 and start is None:
            start = f // 16 * 28
        if fl & 1:
            end = f // 16 * 28 + 28
            break
    return start, end


def trim(data):
    """Drop the zero padding after the last non-zero 16-byte frame."""
    n = len(data)
    while n >= 16 and not any(data[n - 16:n]):
        n -= 16
    return data[:n]


def decode(data, channels=CHANNELS, interleave=INTERLEAVE):
    chans = [decode_mono(bytes(c))[0] for c in split(trim(data), channels,
                                                      interleave)]
    n = min(len(c) for c in chans)
    return [c[:n] for c in chans]


def write_wav(path, chans, rate=RATE):
    n = len(chans[0])
    frames = bytearray(n * 2 * len(chans))
    fmt = struct.Struct("<h")
    k = 0
    for i in range(n):
        for c in chans:
            fmt.pack_into(frames, k, c[i])
            k += 2
    with wave.open(path, "wb") as w:
        w.setnchannels(len(chans))
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(bytes(frames))


def stats(chans, rate=RATE):
    n = len(chans[0])
    rms = [math.sqrt(sum(s * s for s in c) / max(n, 1)) for c in chans]
    peak = [max((abs(s) for s in c), default=0) for c in chans]
    return n / rate, rms, peak


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("entry", nargs="?", type=int, help="D_AUDIO.BIN entry")
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--file", help="decode an already-extracted entry file")
    ap.add_argument("--container", default="D_AUDIO.BIN")
    ap.add_argument("-o", "--out", default="extracted-ygo/wav")
    ap.add_argument("--rate", type=int, default=RATE)
    ap.add_argument("--channels", type=int, default=CHANNELS)
    ap.add_argument("--interleave", type=lambda s: int(s, 0), default=INTERLEAVE)
    ap.add_argument("--stats", action="store_true",
                    help="print duration/RMS/peak/loop instead of writing")
    a = ap.parse_args()
    jobs = []
    if a.file:
        jobs.append((os.path.splitext(os.path.basename(a.file))[0],
                     open(a.file, "rb").read()))
    else:
        import ygo_disc
        disc = ygo_disc.Disc()
        ids = [i for i, _, s in disc.entries(a.container) if s] if a.all \
            else [a.entry]
        if ids == [None]:
            ap.error("give ENTRY, --all or --file")
        stem = os.path.splitext(a.container)[0]
        for i in ids:
            jobs.append(("%s_%04d" % (stem, i), disc.read(a.container, i)))
    if not a.stats:
        os.makedirs(a.out, exist_ok=True)
    for name, data in jobs:
        chans = decode(data, a.channels, a.interleave)
        ls, le = loop_points(data, a.channels, a.interleave)
        if a.stats:
            dur, rms, peak = stats(chans, a.rate)
            print("%s  %.2f s  rms %s  peak %s  loop %s..%s" % (
                name, dur, [round(r) for r in rms], peak,
                "-" if ls is None else "%.2fs" % (ls / a.rate),
                "-" if le is None else "%.2fs" % (le / a.rate)))
            continue
        path = os.path.join(a.out, name + ".wav")
        write_wav(path, chans, a.rate)
        print("%s  %.2f s" % (path, len(chans[0]) / a.rate))


if __name__ == "__main__":
    main()
