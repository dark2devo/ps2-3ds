#!/usr/bin/env python3
"""Reads sdmc:/ygocmc_prof.bin (platform/3ds-ygo/prof3ds.c, a PROF=1
build) and ranks the EE's functions by their own time (self: the sample's
innermost function, with no runtime tag) and by their time with all they
call (total: the function is anywhere in the sample's chain; counted once
per sample). Runtime work (VIF1 parser, sound) is shown by tag.

Usage: tools/ygo_prof.py ygocmc_prof.bin [-n 40] [--edges] [--under ADDR]
  --under ADDR  only samples whose chain holds ADDR; ranks what runs below
"""
import argparse
import collections
import struct

GAP = 0xffffffff     # deep chains keep 16 outermost + 47 innermost entries

TAGS = ["", "VIF1 parser", "sound", "wait", "GIF PATH3 DMA", "DMA kick",
        "VIF1 UNPACK quick", "VIF1 UNPACK", "VIF1 DIRECT", "VIF1 MSCAL",
        "VU thread wake", "VIF1 raw run put", "irq check", "VIF1 UNPACK scan",
        "VIF1 state"]


def read(path):
    data = open(path, "rb").read()
    magic, ns, nw = struct.unpack_from("<III", data)
    if magic != 0x31465059:
        raise SystemExit("not a YPF1 file")
    w = struct.unpack_from("<%dI" % nw, data, 12)
    out, i = [], 0
    while i < nw:
        tag, k = w[i] >> 16, w[i] & 0xffff
        out.append((tag, w[i + 1:i + 1 + k]))
        i += 1 + k
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("file")
    ap.add_argument("-n", type=int, default=40)
    ap.add_argument("--range", help="samples A:B only (the log's counts)")
    ap.add_argument("--edges", action="store_true")
    ap.add_argument("--under", type=lambda s: int(s, 16))
    a = ap.parse_args()
    samples = read(a.file)
    if a.range:
        lo, hi = a.range.split(":")
        samples = samples[int(lo or 0):int(hi) if hi else None]
    if a.under is not None:
        samples = [(t, c[c.index(a.under) + 1:]) for t, c in samples
                   if a.under in c]
    n = len(samples)
    self_, total, edges, tags = (collections.Counter() for _ in range(4))
    for tag, chain in samples:
        tags[TAGS[tag] if tag < len(TAGS) else str(tag)] += 1
        if tag:
            self_[TAGS[tag]] += 1
        elif chain:
            self_["%08x" % chain[-1]] += 1
        else:
            self_["(no EE function)"] += 1
        for f in set(chain) - {GAP}:
            total["%08x" % f] += 1
        for e in set(zip(chain, chain[1:])) - {e for e in zip(chain, chain[1:]) if GAP in e}:
            edges["%08x -> %08x" % e] += 1
    print("%d samples" % n)
    print("by tag: " + ", ".join("%s %.1f%%" % (k or "EE code", v * 100 / n)
                                for k, v in tags.most_common()))
    print("\n  self   name")
    for k, v in self_.most_common(a.n):
        print("%5.1f%%  %s" % (v * 100 / n, k))
    print("\n total   self   function")
    for k, v in total.most_common(a.n):
        print("%5.1f%% %5.1f%%   %s" % (v * 100 / n, self_[k] * 100 / n, k))
    if a.edges:
        print("\n total   caller -> callee")
        for k, v in edges.most_common(a.n):
            print("%5.1f%%   %s" % (v * 100 / n, k))


if __name__ == "__main__":
    main()
