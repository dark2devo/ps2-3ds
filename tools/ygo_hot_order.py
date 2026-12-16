#!/usr/bin/env python3
"""The order of the recompiled functions in the 3DS binary, from profiles.

The EE code is 11 MB, of which a 3D scene runs ~1 MB, in functions spread
over all of it. This reads sdmc:/ygocmc_prof.bin files (a PROF=1 build,
docs/ygo/perf.md) and writes the functions seen, in the order to link them:
callees next to the caller that calls them most (call-chain clustering,
clusters of up to --cluster bytes), the clusters by samples a byte.
platform/3ds-ygo/Makefile turns the list into a linker ordering file.

Usage: tools/ygo_hot_order.py --elf ygo3ds/build/YGO-CMC-3DS.elf \\
           prof.bin... > platform/3ds-ygo/hot_funcs.txt
"""
import argparse
import collections
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ygo_prof  # noqa: E402


def sizes(elf, nm):
    out = {}
    text = subprocess.run([nm, "-S", elf], capture_output=True, text=True,
                          check=True).stdout
    for line in text.splitlines():
        p = line.split()
        if len(p) == 4 and p[3].startswith("f_") and len(p[3]) == 10:
            out[int(p[3][2:], 16)] = int(p[1], 16)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--elf", required=True, help="a normal (not PROF) build")
    ap.add_argument("--nm", default=os.environ.get(
        "DEVKITARM", "/opt/devkitpro/devkitARM") + "/bin/arm-none-eabi-nm")
    ap.add_argument("--cluster", type=int, default=16384)
    ap.add_argument("prof", nargs="+")
    a = ap.parse_args()
    size = sizes(a.elf, a.nm)
    weight, edges = collections.Counter(), collections.Counter()
    n = 0
    for path in a.prof:
        for tag, chain in ygo_prof.read(path):
            n += 1
            # its own time; a function only passed through counts a little
            for f in set(chain):
                weight[f] += 0.02
            if chain:
                weight[chain[-1]] += 0.2 if tag else 1
            for e in zip(chain, chain[1:]):
                edges[e] += 1
    hot = [f for f in weight if f in size]
    cluster = {f: [f] for f in hot}
    total = {f: size[f] for f in hot}
    caller = {}
    for (p, c), k in edges.items():
        if p in size and c in size and p != c and \
                k > caller.get(c, (0, 0))[0]:
            caller[c] = (k, p)
    for f in sorted(hot, key=lambda f: (-weight[f], f)):
        if f not in caller:
            continue
        to, frm = cluster[caller[f][1]], cluster[f]
        if to is frm or total[to[0]] + total[frm[0]] > a.cluster:
            continue
        total[to[0]] += total[frm[0]]
        to.extend(frm)
        for g in frm:
            cluster[g] = to
    uniq = {id(c): c for c in cluster.values()}.values()
    order = sorted(uniq, key=lambda c: (
        -sum(weight[f] for f in c) / sum(size[f] for f in c), c[0]))
    print("# tools/ygo_hot_order.py: %d functions, %d KB, %d samples"
          % (len(hot), sum(size[f] for f in hot) // 1024, n))
    for c in order:
        for f in c:
            print("%08x" % f)


if __name__ == "__main__":
    main()
