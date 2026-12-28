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
 * until the next line. '#' starts a comment. "VSYNC attack": from there
 * the battle is played by itself (autoplay, below); "VSYNC manual": autoplay
 * ends there, only the lines after it press (tests whose presses come from
 * the front end too, such as the 3DS's taps=). "VSYNC jump C R" puts
 * the battle's cursor on square C,R (ps2rt_cursor_jump; below 0: from the
 * far edge). "VSYNC poke ADDR
 * SIZE VALUE" sets 1, 2 or 4 bytes (hex but SIZE; tests). Lines "symbol C R",
 * "place C R", "summon C R", "move C R C2 R2" are autoplay's tasks, in
 * that order (tasks_step).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "ps2rt.h"

static struct { uint32_t area; int port, slot; } pads[4];
static int npads;
static struct { uint32_t vsync; uint16_t buttons; } script[4096];
static int nscript;
static uint32_t frame_no, attack_from, manual_from;
static struct { uint32_t vsync; int col, row; } jumps[64];
static int njumps;
static struct { uint32_t vsync, at, size, val; } pokes[64];
static int npokes;
enum { T_SYMBOL, T_PLACE, T_SUMMON, T_MOVE };
static struct { int type, c, r, c2, r2; } tasks[8];
static int ntasks;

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
        unsigned pa, ps, pv;
        int c, r, c2, r2;
        char w[16];
        if (strstr(line, "manual"))
            manual_from = (uint32_t)strtoul(line, NULL, 10);
        else if (strstr(line, "attack"))
            attack_from = (uint32_t)strtoul(line, NULL, 10);
        else if (sscanf(line, "%lu jump %d %d", &v, &c, &r) == 3) {
            if (njumps < 64) {
                jumps[njumps].vsync = (uint32_t)v;
                jumps[njumps].col = c;
                jumps[njumps++].row = r;
            }
        } else if (sscanf(line, "%lu poke %x %u %x", &v, &pa, &ps, &pv) == 4) {
            if (npokes < 64 && (ps == 1 || ps == 2 || ps == 4) && pa < EE_RAM_SIZE - 4u) {
                pokes[npokes].vsync = (uint32_t)v;
                pokes[npokes].at = pa;
                pokes[npokes].size = ps;
                pokes[npokes++].val = pv;
            }
        } else if (sscanf(line, " %15s %d %d", w, &c, &r) == 3 && ntasks < 8 &&
                   (!strcmp(w, "symbol") || !strcmp(w, "place") || !strcmp(w, "summon") ||
                    (!strcmp(w, "move") && sscanf(line, " move %d %d %d %d", &c, &r, &c2, &r2) == 4))) {
            tasks[ntasks].type = w[0] == 's' ? (w[1] == 'y' ? T_SYMBOL : T_SUMMON)
                               : w[0] == 'p' ? T_PLACE : T_MOVE;
            tasks[ntasks].c = c;
            tasks[ntasks].r = r;
            tasks[ntasks].c2 = c2;
            tasks[ntasks++].r2 = r2;
        }
        else if (sscanf(line, "%lu %lx", &v, &b) == 2) {
            script[nscript].vsync = (uint32_t)v;
            script[nscript].buttons = (uint16_t)b;
            nscript++;
        }
    }
    fclose(f);
    return nscript;
}

/* ---- "VSYNC attack" ----
 * A battle without fixed times (the opponent's turn is not equally long in
 * every build): ends the player's turns until one of the player's monsters
 * is attacked, turns the battle animation on and goes on to the attack
 * scene, notes its vsync in rt.scene_vsync and stops 1000 vsyncs later.
 * The memory is docs/ygo/board.md's. Whether it is the player's turn it
 * finds out with ps2rt_cursor_jump, which the game must be listening for. */
#define AP_STEP 60u
static int rs16(uint32_t a) { return (int16_t)(rt.ram[a] | rt.ram[a + 1u] << 8); }
static uint32_t rw(uint32_t a) { uint32_t w; memcpy(&w, rt.ram + a, 4); return w; }

/* the move's squares are shown: a square with bit 0x01 of its byte +2 */
static int move_shown(uint32_t b)
{
    uint32_t i = rw(b + 36u), h, sq;
    if (i > 7u || (h = rw(b + 4u + 4u * i)) >= EE_RAM_SIZE - 2u ||
        (sq = rw(b + 48u)) >= EE_RAM_SIZE - 16u * 40u * 40u)
        return 0;
    for (uint32_t k = 0; k < (uint32_t)rt.ram[h] * rt.ram[h + 1u] && k < 1600u; k++)
        if (rt.ram[sq + 16u * k + 2u] & 1u)
            return 1;
    return 0;
}

#define PIECE(i) (0x4fea10u + 0x240u * (uint32_t)(i))
static int on_board(uint32_t i) { return rt.ram[PIECE(i) + 0x157u] && (int8_t)rt.ram[PIECE(i) + 0x95u] >= 0; }

/* the slot of the player's monster on c,r (0 none) */
static uint32_t player_at(int c, int r)
{
    for (uint32_t i = 1; i < 16u; i++) {
        float x[3];
        memcpy(x, rt.ram + PIECE(i) + 32u, 12);
        if (on_board(i) && (int)x[0] / 10 == c && (int)x[2] / 10 == r)
            return i;
    }
    return 0;
}

/* a script's jump: below 0 from the board's far edge (-1 its last column) */
static void jump_to(int c, int r)
{
    const uint32_t b = rw(0x5033a0u), i = b && b < EE_RAM_SIZE - 64u ? rw(b + 36u) : 8u;
    const uint32_t h = i < 8u ? rw(b + 4u + 4u * i) : 0u;
    if (h && h < EE_RAM_SIZE - 2u)
        ps2rt_cursor_jump(c < 0 ? c + rt.ram[h] : c, r < 0 ? r + rt.ram[h + 1u] : r);
}

/* a monster of the player's waits to be placed */
static int player_waiting(void)
{
    for (uint32_t i = 1; i < 16u; i++)
        if (rt.ram[PIECE(i) + 0x157u] && (int8_t)rt.ram[PIECE(i) + 0x95u] < 0)
            return 1;
    return 0;
}

/* ---- autoplay's tasks ----
 * symbol C R: when the game asks for the Symbol's square (placement squares
 * shown, the Symbol not on the board) it goes to C,R. place C R: the same
 * for the monster waiting to be placed. summon C R, move C R C2 R2: one of
 * the player's turns each, then End Turn: the capsule on C,R summoned (done
 * when its PP, +0x158, is no longer the capsule's, +0x15c), or the monster
 * moved. CROSS goes through the menus between (Manual place and the
 * monster are their first entries). Whose turn it is: a jump to an empty
 * square other than the cursor's (11,10 or 10,10) moves the cursor only on
 * the player's turn. A jump can take a step to land: CROSS only once the
 * cursor is there. */
static int ti, tstate, probe_c = -1, probe_r;   /* tstate: 1 doing, 2 done */

static uint16_t go_press(int c, int r, int cx, int cy)
{
    if (cx != c || cy != r) {
        ps2rt_cursor_jump(c, r);
        return 0;
    }
    return 0x4000;
}

static void probe(int cx, int cy)
{
    probe_c = cx == 11 && cy == 10 ? 10 : 11;
    probe_r = 10;
    ps2rt_cursor_jump(probe_c, probe_r);
}

static uint16_t tasks_step(uint32_t b, int cx, int cy, int hl, int mode, int on,
                           uint32_t *same, uint32_t *presses, uint32_t *prompt)
{
    const int pend = ti < ntasks ? tasks[ti].type : -1;
    const int c = pend >= 0 ? tasks[ti].c : 0, r = pend >= 0 ? tasks[ti].r : 0;
    if (pend == T_SYMBOL || pend == T_PLACE) {
        if (pend == T_SYMBOL ? on_board(0) : player_at(c, r) != 0) {
            ti++;
            return 0;
        }
        if (mode == 11 && move_shown(b) && (pend == T_SYMBOL ? rt.ram[PIECE(0) + 0x157u] != 0
                                                             : player_waiting()))
            return go_press(c, r, cx, cy);
        if (*same > 2) {
            *same = 0;
            return 0x4000;
        }
        return 0;
    }
    if (tstate == 1) {
        const uint32_t i = player_at(c, r);
        int done = 0;
        if (pend == T_SUMMON)
            done = i && rs16(PIECE(i) + 0x158u) != rs16(PIECE(i) + 0x15cu);
        else
            done = player_at(tasks[ti].c2, tasks[ti].r2) != 0 && mode == 11;
        if (done) {
            ti++;
            tstate = 2;
            probe(cx, cy);
            return 0;
        }
        if (mode != 11)
            return 0;                   /* (moving, summoning) */
        if (pend == T_MOVE && move_shown(b))
            return go_press(tasks[ti].c2, tasks[ti].r2, cx, cy);
        return go_press(c, r, cx, cy);
    }
    if (tstate == 0 && hl > 0 && hl < 16 && on) {   /* a monster of the player's is attacked */
        ++*prompt;
        return *prompt == 3 ? 0x0800 : *prompt > 5 ? 0x4000 : 0;
    }
    if (*prompt)
        return 0x4000;                  /* what they have to say */
    if (probe_c >= 0 && cx == probe_c && cy == probe_r) {
        probe_c = -1;                   /* the player's turn */
        if (tstate == 0 && pend >= 0) {
            tstate = 1;
            return 0;
        }
        tstate = 0;
        *presses = 2;                   /* the menu, End Turn, Yes */
        return 0x4000;
    }
    if (mode == 11 && *same > 0) {
        probe(cx, cy);
        if (*same > 4) {
            *same = 0;
            return 0x4000;
        }
    }
    return 0;
}

static uint16_t autoplay(void)
{
    static uint32_t next, until, was, same, presses, prompt;
    static uint16_t held;
    const uint32_t v = rt.vsync_count;
    if (rt.scene_vsync || !attack_from || v < attack_from)
        return 0;
    if (v < until)
        return held;
    if (v < next)
        return 0;
    next = v + AP_STEP;
    uint32_t b, key = 2166136261u;
    memcpy(&b, rt.ram + 0x5033a0u, 4);
    if (b < 0x100000u || b >= EE_RAM_SIZE - 80u)
        return 0;
    const int cx = rs16(0x4fe920u), cy = rs16(0x4fe922u), hl = rs16(0x4fe968u), mode = rt.ram[b + 69u];
    uint16_t press = 0;
    for (uint32_t i = 0; i < 32u; i++) {
        float p[3];
        memcpy(p, rt.ram + 0x4fea10u + 0x240u * i + 32u, 12);
        key = (key ^ (uint32_t)((int)p[0] / 10 << 8 | ((int)p[2] / 10 & 255))) * 16777619u;
    }
    key = (key ^ (uint32_t)(cx << 16 | cy << 8 | mode)) * 16777619u;
    same = key == was ? same + 1u : 0u;
    was = key;
    /* (it keeps the last piece while the cursor is on an empty square) */
    const uint32_t pc = 0x4fea10u + 0x240u * (uint32_t)(hl & 31);
    float px[3];
    memcpy(px, rt.ram + pc + 32u, 12);
    const int on = (int)px[0] / 10 == cx && (int)px[2] / 10 == cy;
    if (prompt && mode == 5) {
        rt_log("attack scene at vsync %u\n", (unsigned)v);
        rt.scene_vsync = v;
        rt.max_vsyncs = v + 1000u;
        return 0;
    }
    if (presses) {                      /* the menu, End Turn, Yes */
        presses--;
        press = 0x4000;
    } else if (ntasks) {
        press = tasks_step(b, cx, cy, hl, mode, on, &same, &presses, &prompt);
    } else if (hl > 0 && hl < 16 && on) {     /* a monster of the player's is attacked */
        prompt++;
        press = prompt == 3 ? 0x0800 : prompt > 5 ? 0x4000 : 0;
    } else if (prompt) {
        press = 0x4000;                 /* what they have to say */
    } else if (cx == 11 && cy == 10 && same < 2) {
        presses = 2;                    /* the jump: the player's turn */
        press = 0x4000;
    } else if (hl == 0 && mode == 11) {
        ps2rt_cursor_jump(11, 10);
        if (same > 5)
            press = same % 2 ? 0x4000 : 0x2000;
    } else if (same > 4) {
        press = 0x4000;
        same = 0;
    }
    held = press;
    until = press ? v + 4u : 0;
    return press;
}

static uint16_t buttons_now(void)
{
    for (int i = 0; i < npokes; i++)
        if (pokes[i].vsync == rt.vsync_count)
            memcpy(rt.ram + pokes[i].at, &pokes[i].val, pokes[i].size);
    for (int i = 0; i < njumps; i++)
        if (jumps[i].vsync == rt.vsync_count)
            jump_to(jumps[i].col, jumps[i].row);
    uint16_t b = 0;
    uint32_t at = 0;
    for (int i = 0; i < nscript; i++)
        if (script[i].vsync <= rt.vsync_count) {
            b = script[i].buttons;
            at = script[i].vsync;
        }
    if (manual_from && rt.vsync_count >= manual_from)
        return at >= manual_from ? b : 0;   /* (the front end's, and the lines after) */
    if (attack_from && rt.vsync_count >= attack_from)
        return autoplay();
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
