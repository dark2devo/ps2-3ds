#!/usr/bin/env python3
"""Compile every generated .c with the host gcc and with devkitARM's
arm-none-eabi-gcc (-c only) and report errors, warnings, object size and
wall time.

    python3 -I ps2recomp/compile_check.py [DIR] [--jobs N] [--host-only]
                                          [--arm-only] [-O LEVEL]

DIR defaults to build-ygo/recomp; objects go to DIR/obj-host, DIR/obj-arm.
arm-none-eabi-gcc is taken from PATH or $DEVKITARM/bin (source
/etc/profile.d/devkit-env.sh).
"""
import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
INC = os.path.join(HERE, "include")

WARN = ["-Wall", "-Wno-unused-label"]
# the 3DS app's flags (ygo3ds/Makefile): ARMv6K MPCore, hard float
ARM_FLAGS = ["-march=armv6k", "-mtune=mpcore", "-mfloat-abi=hard",
             "-mtp=soft", "-mword-relocations", "-ffunction-sections"]


def find_arm_gcc():
    p = shutil.which("arm-none-eabi-gcc")
    if p:
        return p
    dk = os.environ.get("DEVKITARM", "/opt/devkitpro/devkitARM")
    p = os.path.join(dk, "bin", "arm-none-eabi-gcc")
    return p if os.path.isfile(p) else None


def compile_one(cc, flags, src, obj):
    t = time.time()
    r = subprocess.run([cc] + flags + ["-c", src, "-o", obj],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                       universal_newlines=True)
    return src, r.returncode, r.stderr, time.time() - t


def run(cc, flags, d, objdir, jobs, label):
    os.makedirs(objdir, exist_ok=True)
    with open(os.path.join(d, "sources.txt")) as f:
        srcs = [os.path.join(d, l.strip()) for l in f if l.strip()]
    t0 = time.time()
    errors = warnings = 0
    worst = (0, "")
    msgs = []
    with concurrent.futures.ThreadPoolExecutor(jobs) as ex:
        futs = [ex.submit(compile_one, cc, flags, s,
                          os.path.join(objdir, os.path.basename(s)[:-2] + ".o"))
                for s in srcs]
        for fu in futs:
            src, rc, err, dt = fu.result()
            if dt > worst[0]:
                worst = (dt, os.path.basename(src))
            if rc:
                errors += 1
            warnings += err.count("warning:")
            if err:
                msgs.append(err)
    wall = time.time() - t0
    size = sum(os.path.getsize(os.path.join(objdir, o))
               for o in os.listdir(objdir) if o.endswith(".o"))
    print("%s: %d files, %d failed, %d warnings, %.1f MB of objects, "
          "%.1fs wall (%d jobs), slowest %s %.1fs"
          % (label, len(srcs), errors, warnings, size / 1e6, wall, jobs,
             worst[1], worst[0]))
    if msgs:
        sys.stdout.write("".join(msgs)[:4000])
    return errors


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("dir", nargs="?",
                    default=os.path.join(REPO, "build-ygo", "recomp"))
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    ap.add_argument("-O", dest="opt", default="1")
    ap.add_argument("--host-only", action="store_true")
    ap.add_argument("--arm-only", action="store_true")
    a = ap.parse_args(argv)
    base = ["-std=c99", "-O" + a.opt, "-I", INC] + WARN
    bad = 0
    if not a.arm_only:
        bad += run("gcc", base, a.dir, os.path.join(a.dir, "obj-host"),
                   a.jobs, "host gcc")
    if not a.host_only:
        arm = find_arm_gcc()
        if not arm:
            print("arm-none-eabi-gcc not found (source "
                  "/etc/profile.d/devkit-env.sh)")
            return 1
        bad += run(arm, base + ARM_FLAGS, a.dir,
                   os.path.join(a.dir, "obj-arm"), a.jobs, "arm-none-eabi-gcc")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
