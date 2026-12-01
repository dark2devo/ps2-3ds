/*
 * pad.c -- PADMAN (servers 0x80000100/0x80000101, libpad 2.7.1 "xpad"
 * numbering) and the pad data areas padman would DMA into EE RAM.
 *
 * RPC buffer (128 bytes): word 0 command, 1 port, 2 slot, 3 result,
 * 4 the EE pad area (open). Commands: 0x01 open, 0x06 set main mode,
 * 0x07 set actuator direction, 0x08 set actuator align, 0x09 get button
 * mask, 0x0a set button info, 0x0b set vref, 0x0c port max, 0x0d slot max,
 * 0x0e close, 0x0f end, 0x10 init, 0x12 module version.
 *
 * A pad area is two 128-byte frames; scePadRead takes the one with the
 * larger frame count. Each vblank both frames get the current state: a
 * DualShock (0x73) in STABLE state with the buttons of the input script.
 *
 * Input script: lines "VSYNC HEXBUTTONS" (PS2 button bits, 1 = pressed:
 * 0x0001 SELECT, 0x0008 START, 0x0010 UP, 0x0020 RIGHT, 0x0040 DOWN,
 * 0x0080 LEFT, 0x1000 TRIANGLE, 0x2000 CIRCLE, 0x4000 CROSS, 0x8000 SQUARE,
 * 0x0400 L1 0x0800 R1 0x0100 L2 0x0200 R2); the buttons hold from that vsync
 * until the next line. '#' starts a comment.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"

static struct { uint32_t area; int port, slot; } pads[4];
static int npads;
static struct { uint32_t vsync; uint16_t buttons; } script[4096];
static int nscript;
static uint32_t frame_no;

int rt_pad_load_script(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    char line[256];
    while (fgets(line, sizeof line, f) && nscript < 4096) {
        char *h = strchr(line, '#');
        if (h)
            *h = 0;
        unsigned long v, b;
        if (sscanf(line, "%lu %lx", &v, &b) == 2) {
            script[nscript].vsync = (uint32_t)v;
            script[nscript].buttons = (uint16_t)b;
            nscript++;
        }
    }
    fclose(f);
    return nscript;
}

static uint16_t buttons_now(void)
{
    uint16_t b = 0;
    for (int i = 0; i < nscript; i++)
        if (script[i].vsync <= rt.vsync_count)
            b = script[i].buttons;
    return b;
}

/* right x, right y, left x, left y */
static uint8_t sticks_now[4] = { 0x80, 0x80, 0x80, 0x80 };

static void fill_frame(uint32_t a, uint16_t buttons)
{
    uint8_t d[32];
    memset(d, 0xff, sizeof d);
    d[0] = 0;                       /* ok */
    d[1] = 0x73;                    /* DualShock, analog, 3 halfwords */
    uint16_t act = (uint16_t)~buttons;
    d[2] = (uint8_t)act;
    d[3] = (uint8_t)(act >> 8);
    memcpy(d + 4, sticks_now, 4);   /* sticks (0x80 centred) */
    rt_wrmem(a, d, 32);
    uint8_t *p = rt_ptr(a, 128);
    if (!p)
        return;
    uint16_t modes[4] = { 0x4, 0x7, 0, 0 };
    memcpy(p + 80, modes, 8);           /* modeTable */
    memcpy(p + 88, &frame_no, 4);       /* frame */
    uint32_t len = 8;
    memcpy(p + 96, &len, 4);            /* length */
    p[100] = 2;                         /* modeConfig (!= currentTask) */
    p[101] = 0x73;                      /* modeCurId */
    p[102] = 3;                         /* model: DualShock 2 */
    p[103] = 1;                         /* buttonDataReady */
    p[104] = 2;                         /* nrOfModes */
    p[105] = 1;                         /* modeCurOffs */
    p[106] = 2;                         /* nrOfActuators */
    p[112] = 6;                         /* state: STABLE */
    p[113] = 0;                         /* reqState: COMPLETE */
    p[114] = 1;                         /* currentTask: update pad */
}

void rt_pad_vblank(void)
{
    frame_no++;
    uint16_t b = buttons_now();
    if (rt.pad_read) {
        uint16_t live = 0;
        rt.pad_read(&live, sticks_now, rt.pad_user);
        b |= live;
    }
    for (int i = 0; i < npads; i++) {
        fill_frame(pads[i].area, b);
        fill_frame(pads[i].area + 128, b);
    }
}

static void put32(uint8_t *b, uint32_t rsize, uint32_t off, uint32_t v)
{
    if (off + 4 <= rsize)
        memcpy(b + off, &v, 4);
}

static uint32_t get32(const uint8_t *b, uint32_t off)
{
    uint32_t v;
    memcpy(&v, b + off, 4);
    return v;
}

int rt_pad_rpc(uint32_t sid, uint32_t fno, uint8_t *send, uint32_t ssize,
               uint8_t *recv, uint32_t rsize)
{
    (void)ssize;
    uint32_t cmd = get32(send, 0), port = get32(send, 4), slot = get32(send, 8);
    memcpy(recv, send, rsize < 128 ? rsize : 128);
    switch (cmd) {
    case 0x01: {    /* open(port, slot, area) */
        uint32_t area = get32(send, 16);
        rt_trace(RT_T_RPC, "  pad open port %u slot %u area %08x\n", port,
                 slot, area);
        if (port < 2 && slot == 0 && npads < 4) {
            pads[npads].area = area;
            pads[npads].port = (int)port;
            pads[npads].slot = (int)slot;
            npads++;
            fill_frame(area, 0);
            fill_frame(area + 128, 0);
        }
        put32(recv, rsize, 12, 1);
        put32(recv, rsize, 20, 0x00090000u + port * 0x100u);
        return 0;
    }
    case 0x0c: put32(recv, rsize, 12, 2); return 0;     /* port max */
    case 0x0d: put32(recv, rsize, 12, 1); return 0;     /* slot max */
    case 0x09: put32(recv, rsize, 12, 0x3ffff); return 0;   /* btn mask */
    case 0x12: put32(recv, rsize, 12, 0x0400); return 0;    /* version */
    case 0x0e:      /* close */
        for (int i = 0; i < npads; i++)
            if (pads[i].port == (int)port && pads[i].slot == (int)slot) {
                pads[i] = pads[--npads];
                break;
            }
        put32(recv, rsize, 12, 1);
        return 0;
    case 0x06: case 0x07: case 0x08: case 0x0a: case 0x0b: case 0x0f:
    case 0x10:
        put32(recv, rsize, 12, 1);
        return 0;
    }
    rt_unimpl(0x9ad00000u ^ cmd ^ (sid << 8) ^ fno, "PADMAN command %x\n", cmd);
    put32(recv, rsize, 12, 0);
    return 0;
}
