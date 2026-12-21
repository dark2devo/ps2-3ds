#!/usr/bin/env python3
"""Steers a game stopped by ygo_pc --explore VSYNC:DIR (platform/pc-ygo).

    tools/ygo_explore.py DIR FROM NAME N [calls] [BUTTONS[:VSYNCS] ...]
    tools/ygo_explore.py DIR quit [NAME ...]        (default: all)

From the state FROM ("start" is the first) a copy plays the buttons, N
vsyncs in all, and becomes the state NAME: DIR/NAME.png, DIR/NAME.ram.
BUTTONS are names joined by + (up down left right x o tri sq l1 r1 l2 r2
start select, - for none); 4 vsyncs each, then 10 of none, unless VSYNCS
says otherwise; @COL,ROW puts the battle's cursor on a square. With "calls" the functions entered are logged to
DIR/NAME.calls and the state does not stay.
"""
import os
import sys
import time

BITS = dict(select=1, start=8, up=0x10, right=0x20, down=0x40, left=0x80,
            l2=0x100, r2=0x200, l1=0x400, r1=0x800, tri=0x1000, o=0x2000,
            x=0x4000, sq=0x8000)


def send(path, line):
    with open(path, "w") as f:
        f.write(line + "\n")


def main():
    d, frm = sys.argv[1:3]
    if frm == "quit":
        names = sys.argv[3:] or [n for n in os.listdir(d) if "." not in n]
        for n in names:
            try:
                fd = os.open(os.path.join(d, n), os.O_WRONLY | os.O_NONBLOCK)
            except OSError:
                continue            # nobody there
            os.write(fd, b"quit\n")
            os.close(fd)
        return
    name, n = sys.argv[3], int(sys.argv[4])
    play = []
    args = sys.argv[5:]
    if args[:1] == ["calls"]:
        play.append(args.pop(0))
    for a in args:
        b, _, k = a.partition(":")
        if b[0] == "@":
            col, row = map(int, b[1:].split(","))
            v = 1 << 31 | row << 24 | col << 16
        else:
            v = 0 if b == "-" else sum(BITS[x] for x in b.split("+"))
        play.append("%x:%d" % (v, int(k or 4)))
        if not k:
            play.append("0:10")
    ram = os.path.join(d, name + ".ram")
    if os.path.exists(ram):
        sys.exit("%s: a state of that name exists" % name)
    send(os.path.join(d, frm), " ".join([name, str(n)] + play))
    end = time.time() + 30 + n * 0.5
    while not os.path.exists(ram):
        if time.time() > end:
            sys.exit("no answer from %s" % name)
        time.sleep(0.05)


main()
