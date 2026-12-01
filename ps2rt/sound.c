/*
 * sound.c -- the sound RPC servers as silent stubs that keep the game's
 * polling going: WinkySoundDriver (0x80006500) and libsd remote
 * (0x80000701). The status words follow docs/ygo/sound.md section 7 (the
 * real mixer is the sound agent's job; this is the interface it replaces).
 *
 * WinkySoundDriver reply (64 bytes): word 0 the command's result, word 1
 * the IOP address of "WinkySoundDriver", word 2 the version 0x400, word 3
 * 0, bytes 16..63 the first 48 bytes of the request.
 */
#include <string.h>
#include "rt.h"

static void put32(uint8_t *b, uint32_t rsize, uint32_t off, uint32_t v)
{
    if (off + 4 <= rsize)
        memcpy(b + off, &v, 4);
}

static uint32_t req32(const uint8_t *send, uint32_t ssize, uint32_t i)
{
    uint32_t v = 0;
    if (i * 4 + 4 <= ssize)
        memcpy(&v, send + i * 4, 4);
    return v;
}

int rt_sound_rpc(uint32_t sid, uint32_t fno, uint8_t *send, uint32_t ssize,
                 uint8_t *recv, uint32_t rsize)
{
    if (sid == 0x80000701) {        /* libsd remote: accept everything */
        rt_trace(RT_T_RPC, "  sdremote %x\n", fno);
        return 0;
    }
    uint32_t cmd = (fno >> 16) & 0xff, result;
    switch (cmd) {
    case 0x02: case 0x03: case 0x10: case 0x11: case 0x16: case 0x17:
        result = req32(send, ssize, 5);         /* loaded / chunk done */
        break;
    case 0x0c: case 0x0d:   /* stream block queued / slot free */
        result = 1;
        break;
    case 0x15:              /* MIDI still playing: no */
    case 0x1b:              /* voice clip status: idle */
    case 0x09: case 0x19:
        result = 0;
        break;
    default:
        result = 1;
        break;
    }
    if (cmd > 0x20 || (fno & 0xffffu))
        rt_unimpl(0x50000000u ^ fno, "WinkySoundDriver fno %08x\n", fno);
    put32(recv, rsize, 0, result);
    put32(recv, rsize, 4, 0x00012960u);
    put32(recv, rsize, 8, 0x400);
    put32(recv, rsize, 12, 0);
    if (rsize > 16) {
        uint32_t n = rsize - 16 < 48 ? rsize - 16 : 48;
        if (n > ssize)
            n = ssize;
        memcpy(recv + 16, send, n);
    }
    return 0;
}
