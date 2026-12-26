#!/usr/bin/env python3
"""Builds the Yu-Gi-Oh! Capsule Monster Coliseum 3DS app from your own disc.

Without arguments it opens a window: choose the disc (an .iso, or a folder
with its files), choose where the result goes, press Build. The result is

    <output>/YGO-CMC-3DS.cia     install it with FBI
    <output>/YGOCMC/             the disc's files: copy it to the SD card

The same without the window:

    ygo_builder.py build --disc game.iso --out DIR [--no-card] [--jobs N]

It runs from the package that tools/ygo_builder_pack.py makes (docs/ygo/
builder.md): the compiler and the compiled runtime are in its sdk/ folder,
the recompiler's scripts in app/. The game's own code is made from the disc
here, on the user's PC; the package holds none of it.

Python 3.8+, standard library only (tkinter for the window). Windows x64.
"""
import argparse
import collections
import concurrent.futures
import hashlib
import json
import os
import queue
import runpy
import shutil
import subprocess
import sys
import tempfile
import threading
import time

NAME = "Yu-Gi-Oh! CMC 3DS Builder"
FROZEN = getattr(sys, "frozen", False)
BASE = os.path.dirname(os.path.abspath(sys.executable if FROZEN else __file__))
APP = os.path.join(BASE, "app")
SDK = os.path.join(BASE, "sdk")
sys.path.insert(0, os.path.join(APP, "tools"))

ELF = "SLUS_209.40"
ELF_SHA256 = "a64bd08616bc2a2c4b3f8f02f899164539fe0f1791528fa4f97c138d41dc324b"
CIA = "YGO-CMC-3DS.cia"
CARD = "YGOCMC"
WIN = os.name == "nt"
# no console windows; the PC stays usable while it builds
FLAGS = (subprocess.CREATE_NO_WINDOW | subprocess.BELOW_NORMAL_PRIORITY_CLASS
         if WIN else 0)
PROGRESS = "@progress "


class BuildError(Exception):
    """A problem the user is told about in one sentence."""


class Cancelled(Exception):
    pass


# --- the disc ---------------------------------------------------------------

class FolderDisc:
    def __init__(self, root):
        self.root = root
        self.files = []
        for d, dirs, names in os.walk(root):
            dirs.sort()
            for n in sorted(names):
                p = os.path.join(d, n)
                st = os.stat(p)
                self.files.append((os.path.relpath(p, root).replace(
                    os.sep, "/"), p, st.st_size, st.st_mtime))

    def chunks(self, entry):
        with open(entry[1], "rb") as f:
            while True:
                b = f.read(4 << 20)
                if not b:
                    return
                yield b

    def close(self):
        pass


def open_disc(path):
    """The disc behind a folder or an .iso, checked for its files."""
    from ygo_iso import Iso, IsoError
    from ygo_make_card import REQUIRED
    if os.path.isdir(path):
        if not os.path.isfile(os.path.join(path, ELF)):
            raise BuildError("%s is not in this folder. Choose the folder "
                             "that holds the disc's files." % ELF)
        disc = FolderDisc(path)
    elif os.path.isfile(path):
        try:
            disc = Iso(path)
        except IsoError as e:
            raise BuildError("Can't read the disc image: %s." % e)
    else:
        raise BuildError("The disc image or folder was not found: %s" % path)
    have = set(e[0] for e in disc.files)
    missing = [f for f in REQUIRED if f not in have]
    if missing:
        disc.close()
        raise BuildError("This is not the disc of Yu-Gi-Oh! Capsule Monster "
                         "Coliseum (SLUS-20940), or files are missing: %s"
                         % ", ".join(missing))
    return disc


def copy_out(disc, entries, dst_root, step):
    """Copy the disc's entries; files already there are left alone."""
    for e in entries:
        dst = os.path.join(dst_root, *e[0].split("/"))
        try:
            st = os.stat(dst)
            if st.st_size == e[2] and e[3] and abs(st.st_mtime - e[3]) < 2:
                step(e[2], e[0])
                continue
        except OSError:
            pass
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        tmp = dst + ".part"
        try:
            with open(tmp, "wb") as f:
                for b in disc.chunks(e):
                    f.write(b)
                    step(len(b), e[0])
            if e[3]:
                os.utime(tmp, (e[3], e[3]))
            os.replace(tmp, dst)
        except BaseException:
            if os.path.exists(tmp):
                os.remove(tmp)
            raise


def inside(path, root):
    path, root = (os.path.normcase(os.path.realpath(p)) for p in (path, root))
    try:
        return path != root and os.path.commonpath([path, root]) == root
    except ValueError:                  # other drives
        return False


# --- the build --------------------------------------------------------------

class Build:
    def __init__(self, disc, out, card=True, jobs=0, any_version=False,
                 keep=None, say=print, progress=lambda f, text: None):
        self.disc_path, self.out, self.card = disc, os.path.abspath(out), card
        self.jobs = jobs or int(os.environ.get("YGO_JOBS", 0)) or \
            max(1, (os.cpu_count() or 2) - 1)
        self.any_version, self.keep = any_version, keep
        self.say, self.progress = say, progress
        self.stop = threading.Event()
        self.procs, self.lock = set(), threading.Lock()

    def cancel(self):
        self.stop.set()
        with self.lock:
            for p in self.procs:
                if p.poll() is not None:
                    continue
                if WIN:                 # with the programs it started
                    subprocess.run(["taskkill", "/T", "/F", "/PID",
                                    str(p.pid)], creationflags=FLAGS,
                                   stdin=subprocess.DEVNULL,
                                   stdout=subprocess.DEVNULL,
                                   stderr=subprocess.DEVNULL)
                else:
                    p.kill()

    def check(self):
        if self.stop.is_set():
            raise Cancelled()

    def run(self, args, what, env=None):
        """One program in the work folder; its output if it fails."""
        with self.lock:
            self.check()
            try:
                p = subprocess.Popen(
                    args, cwd=self.work, env=env or self.env,
                    stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT, creationflags=FLAGS)
            except OSError as e:
                raise BuildError("Can't start %s (%s). An antivirus may have "
                                 "blocked it, or the package isn't complete."
                                 % (os.path.basename(args[0]), e))
            self.procs.add(p)
        try:
            text = p.communicate()[0].decode("utf-8", "replace")
        finally:
            with self.lock:
                self.procs.discard(p)
        self.check()
        if p.returncode:
            raise BuildError("%s failed (code %d):\n%s"
                             % (what, p.returncode, text.strip()[-3000:]))
        return text

    def script(self, path, *args):
        """One of app/'s scripts, by this Python (or this program's own)."""
        me = ([os.path.join(BASE, "ygo-builder-cli.exe")] if FROZEN else
              [sys.executable, "-I", "-X", "utf8", os.path.abspath(__file__)])
        return self.run(me + ["script", os.path.join(APP, *path.split("/"))]
                        + list(args), os.path.basename(path))

    def tool(self, *path):
        return os.path.join(SDK, *path)

    def build(self):
        t0 = time.time()
        try:
            with open(self.tool("sdk.json"), encoding="utf-8") as f:
                self.sdk = json.load(f)
        except OSError:
            raise BuildError("The sdk folder is missing next to this program. "
                             "Unpack the whole zip first, then start it.")
        disc = open_disc(self.disc_path)
        made_tmp = None
        try:
            card_dir = os.path.join(self.out, CARD)
            if os.path.isdir(self.disc_path) and self.card and \
                    inside(card_dir, self.disc_path):
                raise BuildError("The output folder is inside the disc's "
                                 "folder. Choose another output folder.")
            os.makedirs(self.out, exist_ok=True)
            if self.keep:
                self.work = os.path.abspath(self.keep)
                os.makedirs(self.work, exist_ok=True)
            else:
                self.work = made_tmp = tempfile.mkdtemp(prefix="ygo_build_")
            self._space(disc, card_dir)
            self._build(disc, card_dir)
        except OSError as e:
            raise BuildError("Can't read or write a file: %s" % e)
        finally:
            disc.close()
            for _ in range(20 if made_tmp else 0):
                shutil.rmtree(made_tmp, ignore_errors=True)
                if not os.path.exists(made_tmp):
                    break
                time.sleep(0.25)        # an antivirus may still read there
        self.progress(1.0, "Done")
        self.say("Finished in %d s." % (time.time() - t0))
        self.say("Install with FBI:   %s" % os.path.join(self.out, CIA))
        if self.card:
            self.say("Copy to the SD card: %s" % card_dir)

    def _space(self, disc, card_dir):
        need = 50 << 20
        if self.card:
            for e in disc.files:
                p = os.path.join(card_dir, *e[0].split("/"))
                if not (os.path.isfile(p) and os.path.getsize(p) == e[2]):
                    need += e[2]
        for where, n in ((self.out, need), (self.work, 700 << 20)):
            free = shutil.disk_usage(where).free
            if free < n:
                raise BuildError("Not enough free space in %s: %d MB needed, "
                                 "%d MB free." % (where, n >> 20, free >> 20))

    def _build(self, disc, card_dir):
        work, sdk = self.work, self.sdk
        small = os.path.join(work, "disc")
        # what the build itself reads: the program, the logo and the music
        need = [e for e in disc.files
                if e[0] in (ELF, "D_SYS.BIN", "D_AUDIO.BIN")]
        rest = disc.files if self.card else []
        total = sum(e[2] for e in need) + sum(e[2] for e in rest)
        done = [0]
        # the progress bar's shares: files, C code, compiling, packing
        share = 0.40 if self.card else 0.10

        def step(n, name):
            self.check()
            done[0] += n
            self.progress(share * done[0] / max(total, 1),
                          "Reading the disc: %s" % name)

        self.say("Reading the disc ...")
        copy_out(disc, need, small, step)
        h = hashlib.sha256()
        with open(os.path.join(small, ELF), "rb") as f:
            h.update(f.read())
        if h.hexdigest() != ELF_SHA256:
            if not self.any_version:
                raise BuildError(
                    "The game program on this disc (%s) is not the version "
                    "this builder was made for: another release, or a changed "
                    "or damaged copy." % ELF)
            self.say("warning: an unknown version of %s" % ELF)
        if rest:
            copy_out(disc, rest, card_dir, step)

        self.env = dict(os.environ, YGO_DISC=small, TMP=work, TEMP=work,
                        TMPDIR=work)
        shutil.copytree(self.tool("inc"), os.path.join(work, "inc"),
                        dirs_exist_ok=True)
        for d in ("gen", "vu", "obj", "art"):
            os.makedirs(os.path.join(work, d), exist_ok=True)

        self.say("Recompiling the game's program ...")
        self.progress(share, "Recompiling the game's program "
                      "(one to three minutes)")
        with concurrent.futures.ThreadPoolExecutor(3) as ex:
            rt = os.path.join(APP, "ps2rt")
            jobs = [
                ex.submit(self.script, "ps2recomp/ps2recomp.py",
                          os.path.join(small, ELF),
                          "--hle", os.path.join(rt, "hle_funcs.txt"),
                          "--entries", os.path.join(rt, "entries.txt"),
                          "-o", "gen", *sdk["recomp_args"]),
                ex.submit(self.script, "ps2recomp/vu/vurecomp.py", "--fast",
                          "-o", "vu"),
                ex.submit(self.script, "tools/ygo_make_banner.py", "--out",
                          "art")]
            self._wait(jobs)

        with open(os.path.join(work, "gen", "sources.txt")) as f:
            gen = f.read().split()
        vu = sorted(n for n in os.listdir(os.path.join(work, "vu"))
                    if n.startswith("vu_blk_") and n.endswith(".c"))
        todo = [("gen/" + n, sdk["gen_flags"]) for n in gen] + \
               [("vu/" + n, sdk["vu_flags"]) for n in vu + ["vu_modules.c"]]
        # the longest first, so that the end isn't one file on one core
        order = sorted(todo, key=lambda t: -os.path.getsize(
            os.path.join(work, t[0])))
        size = sum(os.path.getsize(os.path.join(work, t[0])) for t in todo)
        self.say("Compiling %d files, %d at a time ..."
                 % (len(todo), self.jobs))
        gcc = self.tool("gcc", "bin", "arm-none-eabi-gcc.exe")
        base, left = share + 0.08, 0.95 - share - 0.08
        built = [0, 0]

        def compile_one(t):
            src, flags = t
            obj = "obj/" + src.replace("/", "_")[:-2] + ".o"
            self.run([gcc] + flags + ["-c", src, "-o", obj],
                     "Compiling " + src)
            with self.lock:
                built[0] += os.path.getsize(os.path.join(work, src))
                built[1] += 1
                self.progress(base + left * built[0] / size,
                              "Compiling: %d of %d" % (built[1], len(todo)))
            return obj

        self.progress(base, "Compiling")
        with concurrent.futures.ThreadPoolExecutor(self.jobs) as ex:
            self._wait([ex.submit(compile_one, t) for t in order])

        self.say("Linking and packing ...")
        self.progress(0.95, "Linking")
        objs = ["obj/" + t[0].replace("/", "_")[:-2] + ".o" for t in todo]
        shutil.copytree(self.tool("lib"), os.path.join(work, "lib"),
                        dirs_exist_ok=True)
        with open(os.path.join(work, "link.rsp"), "w") as f:
            for a in sdk["link"]:
                f.write("\n".join(objs) + "\n" if a == "@GAME@" else a + "\n")
        self.run([self.tool("gcc", "arm-none-eabi", "bin", "ld.exe"),
                  "@link.rsp", "-o", "game.elf"], "Linking")

        self.progress(0.97, "Packing the CIA")
        shutil.copyfile(self.tool("app.rsf"), os.path.join(work, "app.rsf"))
        bt = self.tool("bin", "bannertool.exe")
        cia = sdk["cia"]
        self.run([bt, "makebanner", "-i", "art/banner.png", "-a",
                  "art/banner.wav", "-o", "banner.bnr"], "Making the banner")
        self.run([bt, "makesmdh", "-s", cia["title"], "-l", cia["title"],
                  "-p", cia["author"], "-i", "art/icon.png", "-o",
                  "icon.icn"], "Making the icon")
        self.run([self.tool("bin", "makerom.exe"), "-f", "cia", "-o",
                  "game.cia", "-DAPP_ENCRYPTED=false", "-target", "t",
                  "-ver", str(cia["version"]), "-elf", "game.elf", "-icon",
                  "icon.icn", "-banner", "banner.bnr", "-rsf", "app.rsf"],
                 "Packing the CIA")
        made = os.path.join(work, "game.cia")
        if not os.path.isfile(made) or os.path.getsize(made) < 1 << 20:
            raise BuildError("The packing program made no CIA.")
        final = os.path.join(self.out, CIA)
        shutil.copyfile(made, final + ".part")
        os.replace(final + ".part", final)

    def _wait(self, jobs):
        """All of them, or the first failure with the others stopped."""
        try:
            for j in concurrent.futures.as_completed(jobs):
                j.result()
        except BaseException as e:
            cancelled = self.stop.is_set()
            for j in jobs:
                j.cancel()
            self.cancel()
            if isinstance(e, Cancelled) and not cancelled:
                # another job's failure stopped this one: find that failure
                for j in jobs:
                    if j.done() and not j.cancelled() and \
                            isinstance(j.exception(), BuildError):
                        raise j.exception()
            raise


# --- the command line -------------------------------------------------------

def cmd_build(a):
    if WIN:
        # a program that can't start (a DLL an antivirus took away) fails
        # with a code; without this it waits behind an error box for ever
        import ctypes
        ctypes.windll.kernel32.SetErrorMode(0x8003)
    last = [0.0, ""]

    def progress(f, text):
        now, step = time.time(), text.split(":")[0]
        if a.progress and (now - last[0] > 0.1 or step != last[1]):
            last[:] = now, step
            print("%s%.4f %s" % (PROGRESS, f, text), flush=True)

    b = Build(a.disc, a.out, not a.no_card, a.jobs, a.any_version, a.keep,
              lambda s: print(s, flush=True), progress)
    if a.watch_stdin:
        # the window closes our stdin to cancel (or by going away itself)
        def watch():
            try:
                while os.read(0, 64):
                    pass
            except OSError:
                pass
            b.cancel()
        threading.Thread(target=watch, daemon=True).start()
    try:
        b.build()
    except BuildError as e:
        print("error: %s" % e, flush=True)
        return 1
    except (Cancelled, KeyboardInterrupt):
        b.cancel()
        print("Cancelled.", flush=True)
        return 2
    return 0


def cmd_selftest(_):
    """Every tool of the package starts, and the compiler makes an object
    (GitHub runs it on the release's package: it has no disc)."""
    if WIN:
        import ctypes
        ctypes.windll.kernel32.SetErrorMode(0x8003)
    import tkinter
    print("tk", tkinter.TkVersion)
    b = Build("", ".", say=print)
    b.work = tempfile.mkdtemp(prefix="ygo_test_")
    try:
        with open(b.tool("sdk.json"), encoding="utf-8") as f:
            sdk = json.load(f)
        b.env = dict(os.environ, TMP=b.work, TEMP=b.work)
        shutil.copytree(b.tool("inc"), os.path.join(b.work, "inc"))
        for name, inc in (("gen", "ee_ops.h"), ("vu", "vu_float.h")):
            with open(os.path.join(b.work, name + ".c"), "w") as f:
                f.write("#include \"%s\"\nfloat t(float a)"
                        "{ return a * 2; }\n" % inc)
            b.run([b.tool("gcc", "bin", "arm-none-eabi-gcc.exe")] +
                  sdk[name + "_flags"] + ["-c", name + ".c", "-o",
                                          name + ".o"], "Compiling " + name)
        b.run([b.tool("gcc", "arm-none-eabi", "bin", "ld.exe"), "-r",
               "gen.o", "-o", "x.o"], "Linking")
        for n in ("makerom.exe", "bannertool.exe"):
            p = subprocess.run([b.tool("bin", n)], stdin=subprocess.DEVNULL,
                               stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT)
            if not p.stdout:            # both print how they are used
                raise BuildError("%s doesn't start (code %d)"
                                 % (n, p.returncode))
        for s in ("ps2recomp/ps2recomp.py", "ps2recomp/vu/vurecomp.py",
                  "tools/ygo_make_banner.py"):
            b.env["YGO_DISC"] = b.work
            b.script(s, "--help")
    except BuildError as e:
        print("error: %s" % e)
        return 1
    finally:
        shutil.rmtree(b.work, ignore_errors=True)
    print("The package works.")
    return 0


def cmd_script(a):
    sys.argv = [a.path] + a.args
    sys.path.insert(0, os.path.dirname(a.path))
    runpy.run_path(a.path, run_name="__main__")
    return 0


# --- the window -------------------------------------------------------------

def gui():
    import tkinter as tk
    from tkinter import filedialog, messagebox, ttk
    if WIN:
        try:
            import ctypes
            ctypes.windll.shcore.SetProcessDpiAwareness(1)
        except (OSError, AttributeError):
            pass

    root = tk.Tk()
    root.title(NAME)
    k = max(1.0, root.winfo_fpixels("1i") / 96)     # the screen's scaling
    root.geometry("%dx%d" % (780 * k, 430 * k))
    pad = {"padx": 8, "pady": 5}
    fr = ttk.Frame(root, padding=10)
    fr.grid(sticky="nsew")
    root.columnconfigure(0, weight=1)
    root.rowconfigure(0, weight=1)
    fr.columnconfigure(1, weight=1)
    fr.rowconfigure(6, weight=1)

    disc, out = tk.StringVar(), tk.StringVar()
    card, status = tk.BooleanVar(value=True), tk.StringVar()
    lines, state = queue.Queue(), {"proc": None, "cancel": False}
    tail = collections.deque(maxlen=40)

    ttk.Label(fr, text="Your game disc").grid(row=0, column=0, sticky="w",
                                              **pad)
    e_disc = ttk.Entry(fr, textvariable=disc, width=60)
    e_disc.grid(row=0, column=1, sticky="ew", **pad)
    b_iso = ttk.Button(fr, text="Choose .iso...")
    b_iso.grid(row=0, column=2, sticky="ew", **pad)
    b_dir = ttk.Button(fr, text="Choose folder...")
    b_dir.grid(row=0, column=3, sticky="ew", **pad)
    ttk.Label(fr, text="Save the result in").grid(row=1, column=0,
                                                  sticky="w", **pad)
    e_out = ttk.Entry(fr, textvariable=out, width=60)
    e_out.grid(row=1, column=1, sticky="ew", **pad)
    b_out = ttk.Button(fr, text="Choose folder...")
    b_out.grid(row=1, column=2, columnspan=2, sticky="ew", **pad)
    c_card = ttk.Checkbutton(
        fr, variable=card, text="Also make the YGOCMC folder for the SD card "
        "(about 2 GB; needed the first time)")
    c_card.grid(row=2, column=1, columnspan=3, sticky="w", **pad)
    bar = ttk.Progressbar(fr, maximum=1.0)
    bar.grid(row=3, column=0, columnspan=4, sticky="ew", **pad)
    ttk.Label(fr, textvariable=status).grid(row=4, column=0, columnspan=2,
                                            sticky="w", **pad)
    b_open = ttk.Button(fr, text="Open the folder", state="disabled")
    b_open.grid(row=4, column=2, sticky="ew", **pad)
    b_go = ttk.Button(fr, text="Build")
    b_go.grid(row=4, column=3, sticky="ew", **pad)
    log = tk.Text(fr, height=12, width=90, state="disabled", wrap="word")
    log.grid(row=6, column=0, columnspan=4, sticky="nsew", **pad)
    inputs = (e_disc, b_iso, b_dir, e_out, b_out, c_card)

    def say(text):
        log.configure(state="normal")
        log.insert("end", text + "\n")
        log.see("end")
        log.configure(state="disabled")

    def picked(path):
        if path:
            disc.set(os.path.normpath(path))
            if not out.get():
                out.set(os.path.join(os.path.expanduser("~"), "YGO-CMC-3DS"))

    def pick_out():
        p = filedialog.askdirectory(title="Where to save the result")
        if p:
            out.set(os.path.normpath(p))

    def running(on):
        for w in inputs:
            w.configure(state="disabled" if on else "normal")
        b_go.configure(text="Cancel" if on else "Build", state="normal")

    def start():
        if not disc.get().strip() or not out.get().strip():
            messagebox.showinfo(NAME, "Choose your game disc and where to "
                                "save the result first.")
            return
        me = ([os.path.join(BASE, "ygo-builder-cli.exe")] if FROZEN else
              [sys.executable, "-X", "utf8", os.path.abspath(__file__)])
        args = me + ["build", "--disc", disc.get().strip(), "--out",
                     out.get().strip(), "--progress", "--watch-stdin"]
        if not card.get():
            args.append("--no-card")
        try:
            p = subprocess.Popen(args, stdin=subprocess.PIPE,
                                 stdout=subprocess.PIPE,
                                 stderr=subprocess.STDOUT,
                                 creationflags=FLAGS)
        except OSError as e:
            messagebox.showerror(NAME, "Can't start the build: %s" % e)
            return
        state.update(proc=p, cancel=False)
        tail.clear()
        b_open.configure(state="disabled")
        bar["value"] = 0
        running(True)

        def read():
            for raw in p.stdout:
                lines.put(raw.decode("utf-8", "replace").rstrip())
            lines.put(("end", p.wait()))
        threading.Thread(target=read, daemon=True).start()

    def cancel():
        state["cancel"] = True
        status.set("Stopping ...")
        b_go.configure(state="disabled")
        try:
            state["proc"].stdin.close()
        except OSError:
            pass

    def go():
        cancel() if state["proc"] else start()

    def finished(code):
        state["proc"] = None
        running(False)
        if code == 0:
            status.set("Done")
            b_open.configure(state="normal")
            messagebox.showinfo(NAME, "The app is ready.\n\n1. Copy the "
                                "YGOCMC folder to the top of the SD card.\n"
                                "2. Install %s with FBI.\n\nBoth hold data "
                                "from your disc: keep them for yourself." % CIA)
        elif state["cancel"]:
            bar["value"] = 0
            status.set("Cancelled")
        else:
            bar["value"] = 0
            status.set("The build failed")
            messagebox.showerror(NAME, "\n".join(tail)[-1200:] or
                                 "The build stopped (code %s)." % code)

    def poll():
        try:
            while True:
                item = lines.get_nowait()
                if isinstance(item, tuple):
                    finished(item[1])
                elif item.startswith(PROGRESS):
                    f, text = item[len(PROGRESS):].split(" ", 1)
                    bar["value"] = float(f)
                    if not state["cancel"]:
                        status.set("%d %%  %s" % (float(f) * 100, text))
                else:
                    if item.startswith("error: ") or tail:
                        tail.append(item[7:] if not tail else item)
                    say(item)
        except queue.Empty:
            pass
        root.after(100, poll)

    def close():
        if state["proc"]:
            if not messagebox.askyesno(NAME, "Stop the build and close?"):
                return
            cancel()
        root.destroy()

    b_iso.configure(command=lambda: picked(filedialog.askopenfilename(
        title="Your disc image", filetypes=[("PS2 disc image", "*.iso"),
                                            ("All files", "*.*")])))
    b_dir.configure(command=lambda: picked(filedialog.askdirectory(
        title="The folder with the disc's files (%s and others)" % ELF)))
    b_out.configure(command=pick_out)
    b_open.configure(command=lambda: os.startfile(out.get().strip())
                     if WIN else None)
    b_go.configure(command=go)
    root.protocol("WM_DELETE_WINDOW", close)
    status.set("Choose your disc, then press Build.")
    # an .iso dropped on the program; "disc output --start" presses Build
    args = [a for a in sys.argv[1:] if a != "--start"]
    if len(args) > 1:
        out.set(args[1])
    if args:
        picked(args[0])
    if "--start" in sys.argv:
        root.after(500, start)
    poll()
    root.mainloop()
    return 0


def main():
    if len(sys.argv) < 2 or os.path.exists(sys.argv[1]):
        return gui()
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("build", help="build without the window")
    p.add_argument("--disc", required=True, help=".iso or folder")
    p.add_argument("--out", required=True, help="output folder")
    p.add_argument("--no-card", action="store_true",
                   help="only the CIA, not the SD card's YGOCMC folder")
    p.add_argument("--jobs", type=int, default=0,
                   help="files compiled at once (default: cores less one)")
    p.add_argument("--any-version", action="store_true",
                   help="go on with an unknown version of the game")
    p.add_argument("--keep", metavar="DIR",
                   help="work in this folder and leave it (for debugging)")
    p.add_argument("--progress", action="store_true", help=argparse.SUPPRESS)
    p.add_argument("--watch-stdin", action="store_true",
                   help=argparse.SUPPRESS)
    p.set_defaults(func=cmd_build)
    p = sub.add_parser("selftest", help="check that the package's tools run")
    p.set_defaults(func=cmd_selftest)
    p = sub.add_parser("script")        # its own steps
    p.add_argument("path")
    p.add_argument("args", nargs=argparse.REMAINDER)
    p.set_defaults(func=cmd_script)
    a = ap.parse_args()
    return a.func(a)


if __name__ == "__main__":
    sys.exit(main())
