#!/usr/bin/env python3
"""Makes the package of tools/ygo_builder.py: a folder (and a .zip) for
Windows with which anyone can build the app from their own disc.

    python3 -I tools/ygo_builder_pack.py --gcc xpack-...-win32-x64.zip \\
        [--python DIR/python.exe --work DIR] [--version v0.1] [--zip]
    python -I tools/ygo_builder_pack.py --exe-into PACKAGE --work DIR [--zip]

The first form runs where devkitPro is (Linux, WSL): it compiles our runtime
and puts the package together. No disc is needed for it. The second runs on
Windows and adds the .exe to a package made without one: GitHub's release
workflow does it in these two steps (.github/workflows/release.yml).

--gcc is the xPack GNU Arm Embedded GCC for win32-x64 (github.com/
xpack-dev-tools/arm-none-eabi-gcc-xpack): a compiler that may be passed on.
devkitPro asks not to pass its own on, so only libraries go in from there.
--python is a Windows Python with PyInstaller, run through WSL interop;
without it the package has no .exe yet and runs with an installed Python
(ygo_builder.py). It must be on a Windows drive, and so must --work.

The result is build-ygo/builder/YGO-CMC-3DS-Builder (docs/ygo/builder.md).
Before it is done the script checks that nothing made from the disc is in.
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NAME = "YGO-CMC-3DS-Builder"
DKP = os.environ.get("DEVKITPRO", "/opt/devkitpro")
DKA = os.path.join(DKP, "devkitARM")

GCC_KEEP = re.compile(
    r"^(bin/arm-none-eabi-gcc\.exe"
    r"|libexec/gcc/arm-none-eabi/[^/]+/(cc1\.exe|lib(gmp|mpfr|mpc|zstd|gcc_s)[^/]*\.dll)"
    r"|arm-none-eabi/bin/(as\.exe|ld\.exe|lib(zstd|gcc_s)[^/]*\.dll)"
    r"|lib/gcc/arm-none-eabi/[^/]+/include(-fixed)?/.*"
    r"|arm-none-eabi/include/(?!c\+\+/).*"
    r"|distro-info/licenses/.*)$")

APP_FILES = """
ps2recomp/ps2recomp.py ps2recomp/analysis.py ps2recomp/codegen.py
ps2recomp/decoder.py ps2recomp/elfload.py ps2recomp/emit.py
ps2recomp/framesave.py ps2recomp/liveness.py ps2recomp/memform.py
ps2recomp/regcache.py ps2recomp/regcache32.py ps2recomp/signext.py
ps2recomp/vu/vurecomp.py
tools/ygo_disc.py tools/ygo_vu.py tools/ygo_tex.py tools/ygo_audio.py
tools/ygo_iso.py tools/ygo_make_card.py tools/ygo_make_banner.py
ps2rt/hle_funcs.txt ps2rt/entries.txt
""".split()
INC_FILES = """
ps2recomp/include/ee_ops.h ps2recomp/include/ee_ctx.h
ps2recomp/include/ee_prof.h ps2rt/rt_hook.h
ps2recomp/vu/vu_state.h ps2recomp/vu/vu_float.h
""".split()

# the scripts in app/ are run from their files: what they import
HIDDEN = """argparse array bisect calendar collections concurrent.futures csv
glob hashlib json math re runpy struct subprocess wave zlib""".split()


def sh(args, **kw):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE,
                          text=True, **kw).stdout


def copy(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copyfile(src, dst)


def make(where, *args):
    return sh(["make", "-s", "--no-print-directory", "-C",
               os.path.join(ROOT, *where)] + list(args),
              env=dict(os.environ, DEVKITPRO=DKP, DEVKITARM=DKA))


def make_vars():
    out = make(("platform", "3ds-ygo"), "print-builder")
    return dict(l.split(" ", 1) for l in out.splitlines() if " " in l)


def flags(text):
    """The Makefile's flags with the paths of the builder's work folder."""
    # devkitARM's GCC takes the 3DS's VFPv2 for armv6k; others are told
    out = ["-mfpu=vfp"]
    for f in text.split():
        f = f.replace(ROOT + "/build-ygo/recomp", "gen")
        f = f.replace(ROOT + "/build-ygo/vu-fast", "vu")
        out.append(f.replace(ROOT + "/", "inc/"))
    bad = [f for f in out if ROOT in f or "/opt/" in f]
    if bad:
        sys.exit("flags with a path of this PC: %s" % bad)
    return out


def app_vars():
    with open(os.path.join(ROOT, "ygo3ds", "Makefile")) as f:
        s = f.read()

    def v(n):
        return re.search(r"^%s\s*:=\s*(.*)$" % n, s, re.M).group(1).strip()
    a, b, c = (int(v("APP_VERSION_" + n)) for n in ("MAJOR", "MINOR", "MICRO"))
    return {"title": v("APP_TITLE"), "author": v("APP_AUTHOR"),
            "version": a << 10 | b << 4 | c}


def build_sdk(sdk, gcc_zip):
    mv = make_vars()
    lib = os.path.join(sdk, "lib")
    os.makedirs(lib)
    strip = os.path.join(DKA, "bin", "arm-none-eabi-strip")
    ar = os.path.join(DKA, "bin", "arm-none-eabi-ar")

    # our own compiled code: the runtime, and the app around it
    jobs = "-j%d" % min(6, os.cpu_count() or 1)
    make(("platform", "3ds-ygo"), jobs, "rt")
    objs = mv["rt_obj"].split()
    if len(set(map(os.path.basename, objs))) != len(objs):
        sys.exit("two runtime objects have one name")
    sh([ar, "rcs", os.path.join(lib, "libygort.a")] + objs)
    # (its Makefile compiles it for the game when the library is there)
    make(("ygo3ds",), jobs, "objs",
         "YGO_LIB=" + os.path.join(lib, "libygort.a"))
    appdir = os.path.join(ROOT, "ygo3ds", "build")
    srcs = sorted(n[:-2] for n in os.listdir(
        os.path.join(ROOT, "ygo3ds", "source")) if n.endswith(".c"))
    for n in srcs:
        copy(os.path.join(appdir, n + ".o"), os.path.join(lib, n + ".o"))
    copy(os.path.join(ROOT, "build-ygo", "3ds", "order.ld"),
         os.path.join(lib, "order.ld"))
    # the 3DS libraries every homebrew app is linked with
    fpu = os.path.join(DKA, "arm-none-eabi", "lib", "armv6k", "fpu")
    gcc = os.path.join(DKA, "bin", "arm-none-eabi-gcc")
    arch = ["-march=armv6k", "-mfloat-abi=hard"]
    for n in ("crti.o", "crtbegin.o", "crtend.o", "crtn.o", "libgcc.a"):
        p = sh([gcc] + arch + ["-print-file-name=" + n]).strip()
        copy(p, os.path.join(lib, n))
    for n in ("3dsx_crt0.o", "libc.a", "libm.a", "libsysbase.a"):
        copy(os.path.join(fpu, n), os.path.join(lib, n))
    copy(os.path.join(DKA, "arm-none-eabi", "lib", "3dsx.ld"),
         os.path.join(lib, "3dsx.ld"))
    for n in ("libctru.a", "libcitro3d.a"):
        copy(os.path.join(DKP, "libctru", "lib", n), os.path.join(lib, n))
    for n in os.listdir(lib):
        if n.endswith((".a", ".o")):
            sh([strip, "-g", os.path.join(lib, n)])

    # as arm-none-eabi-gcc -specs=3dsx.specs and ygo3ds/Makefile link it
    link = ["-X", "-T", "lib/3dsx.ld", "-d", "--emit-relocs", "--use-blx",
            "--gc-sections",
            "--defsym=__sync_synchronize=__sync_synchronize_dmb",
            "--wrap=svcBreak", "--section-ordering-file", "lib/order.ld",
            "lib/3dsx_crt0.o", "lib/crti.o", "lib/crtbegin.o"]
    link += ["lib/%s.o" % n for n in srcs]
    link += ["@GAME@", "lib/libygort.a", "lib/libcitro3d.a", "lib/libctru.a",
             "lib/libm.a", "--start-group", "lib/libgcc.a", "lib/libc.a",
             "lib/libsysbase.a", "--end-group", "lib/crtend.o", "lib/crtn.o"]
    with open(os.path.join(sdk, "sdk.json"), "w") as f:
        json.dump({"gen_flags": flags(mv["gen_flags"]),
                   "vu_flags": flags(mv["vu_flags"]),
                   "recomp_args": mv["recomp_args"].split(),
                   "link": link, "cia": app_vars()}, f, indent=1)

    for p in INC_FILES:
        copy(os.path.join(ROOT, p), os.path.join(sdk, "inc", p))
    copy(os.path.join(ROOT, "ygo3ds", "meta", "app.rsf"),
         os.path.join(sdk, "app.rsf"))
    for n in ("makerom.exe", "bannertool.exe"):
        copy(os.path.join(ROOT, "tools", "3ds-bin", n),
             os.path.join(sdk, "bin", n))
    with zipfile.ZipFile(gcc_zip) as z:
        for i in z.infolist():
            p = i.filename.split("/", 1)[-1]
            if i.is_dir() or not GCC_KEEP.match(p) or ".." in p:
                continue
            q = os.path.join(sdk, "gcc", *p.split("/"))
            os.makedirs(os.path.dirname(q), exist_ok=True)
            with open(q, "wb") as f:
                f.write(z.read(i))



def build_exe(python, work, dst):
    """ygo-builder.exe (the window) and ygo-builder-cli.exe, one folder."""
    w = os.path.join(work, "exe")
    if os.path.isdir(w):
        shutil.rmtree(w)
    os.makedirs(w)
    copy(os.path.join(ROOT, "tools", "ygo_builder.py"),
         os.path.join(w, "ygo_builder.py"))
    spec = """
a = Analysis(["ygo_builder.py"], hiddenimports=%r,
             excludes=["ygo_iso", "ygo_make_card"])
pyz = PYZ(a.pure)
opt = [("X utf8", None, "OPTION")]
gui = EXE(pyz, a.scripts, opt, exclude_binaries=True, name="ygo-builder",
          console=False, upx=False)
cli = EXE(pyz, a.scripts, opt, exclude_binaries=True, name="ygo-builder-cli",
          console=True, upx=False)
COLLECT(gui, cli, a.binaries, a.datas, name="out", upx=False)
""" % HIDDEN
    with open(os.path.join(w, "b.spec"), "w") as f:
        f.write(spec)
    r = subprocess.run([python, "-m", "PyInstaller", "--noconfirm",
                        "--log-level", "WARN", "b.spec"], cwd=w)
    if r.returncode:
        sys.exit("PyInstaller failed")
    shutil.copytree(os.path.join(w, "dist", "out"), dst, dirs_exist_ok=True)


def check_clean(dst):
    """Nothing of the disc may be in the package: no file of its, no
    generated code, and no 64 bytes of the game's program."""
    elf = b""
    p = os.path.join(ROOT, "PS2 Files", "YGO-CMC", "SLUS_209.40")
    if os.path.isfile(p):
        with open(p, "rb") as f:
            elf = f.read()
    grams = set()
    for i in range(0x1000, len(elf) - 64, 64):
        b = elf[i:i + 64]
        if len(set(b)) > 16:
            grams.add(b)
    # a block of 64 at a multiple of 64 there, at any place here
    heads = set(g[:8] for g in grams)
    sources = os.listdir(os.path.join(ROOT, "ygo3ds", "source"))
    bad = []
    for d, _, names in os.walk(dst):
        for n in names:
            p = os.path.join(d, n)
            rel = os.path.relpath(p, dst)
            if re.search(r"recomp_\d|vu_blk|vu_modules|\.cia$|\.elf$|\.iso$"
                         r"|SLUS|\.BIN$|\.PSS$|(banner|icon)\.(png|wav|bnr|icn)$", rel):
                bad.append(rel)
            # Others' programs and libraries share standard tables with the
            # game's own C library (CRC, character classes, digits of pi):
            # the bytes are compared in what is ours
            lib = os.path.join("sdk", "lib", "")
            ours = rel.startswith(("app", os.path.join("sdk", "inc"))) or (
                rel.startswith(lib) and
                (n == "libygort.a" or n[:-2] + ".c" in sources))
            if not ours:
                continue
            with open(p, "rb") as f:
                data = f.read()
            for i in range(0, len(data) - 63):
                if data[i:i + 8] in heads and data[i:i + 64] in grams:
                    bad.append("%s: 64 bytes of the game at %d" % (rel, i))
                    break
    if bad:
        sys.exit("the package holds game data:\n  " + "\n  ".join(bad))
    print("checked: nothing of the disc in the package%s"
          % ("" if elf else " (by names; there is no disc here)"))


def finish(dst, a):
    check_clean(dst)
    n = sum(os.path.getsize(os.path.join(d, f))
            for d, _, fs in os.walk(dst) for f in fs)
    print("%s: %.0f MB" % (dst, n / 1e6))
    if a.zip:
        name = dst + ("-" + a.version if a.version else "")
        z = shutil.make_archive(name, "zip", os.path.dirname(dst),
                                os.path.basename(dst))
        print("%s: %.0f MB" % (z, os.path.getsize(z) / 1e6))


def main():
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("--gcc")
    ap.add_argument("--exe-into", metavar="PACKAGE")
    ap.add_argument("--version", default="", help="the release's tag")
    ap.add_argument("--python")
    ap.add_argument("--work", help="a folder on a Windows drive")
    ap.add_argument("--zip", action="store_true")
    a = ap.parse_args()
    if (a.python or a.exe_into) and not a.work:
        ap.error("--python and --exe-into need --work")
    if a.exe_into:
        dst = os.path.abspath(a.exe_into)
        build_exe(sys.executable, a.work, dst)
        finish(dst, a)
        return
    if not a.gcc:
        ap.error("--gcc is needed")
    top = os.path.join(ROOT, "build-ygo", "builder")
    dst = os.path.join(top, NAME)
    if os.path.isdir(dst):
        shutil.rmtree(dst)
    os.makedirs(dst)
    build_sdk(os.path.join(dst, "sdk"), a.gcc)
    for p in APP_FILES:
        copy(os.path.join(ROOT, p), os.path.join(dst, "app", p))
    # the recompiler reads the runtime's sources for the functions they call
    for n in sorted(os.listdir(os.path.join(ROOT, "ps2rt"))):
        if n.endswith(".c"):
            copy(os.path.join(ROOT, "ps2rt", n),
                 os.path.join(dst, "app", "ps2rt", n))
    copy(os.path.join(ROOT, "tools", "ygo_builder.py"),
         os.path.join(dst, "ygo_builder.py"))
    copy(os.path.join(ROOT, "LICENSE"), os.path.join(dst, "LICENSE.txt"))
    for n in ("README.txt", "THIRD-PARTY.txt"):
        with open(os.path.join(ROOT, "tools", "ygo_builder", n)) as f:
            text = f.read()
        rev = sh(["git", "-C", ROOT, "describe", "--always", "--dirty",
                  "--exclude=*"]).strip()
        with open(os.path.join(dst, n), "w", newline="\r\n") as f:
            f.write(text.replace("@REV@", rev).replace(
                "@VERSION@", a.version or "development version"))
    if a.python:
        build_exe(a.python, a.work, dst)
    finish(dst, a)


if __name__ == "__main__":
    main()
