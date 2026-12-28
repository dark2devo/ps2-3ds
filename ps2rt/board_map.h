/*
 * board_map.h -- the battle's pieces and their reach, read from the EE's
 * memory (docs/ygo/board.md); it needs nothing else, so that
 * tools/ygo_board_check.c can hold it against states of the game on the PC.
 */
#ifndef BOARD_MAP_H
#define BOARD_MAP_H
#include <stdint.h>
#include <string.h>

#define BM_PIECES 0x004fea10u
#define BM_SIZE   0x240u
#define BM_N      32
#define BM_RAM    0x02000000u
#define BM_MOVE   0x01u                 /* as the squares' byte +2 has them */
#define BM_ATTACK 0x10u

static inline uint32_t bm_u32(const uint8_t *ram, uint32_t a)
{
    uint32_t v;
    memcpy(&v, ram + (a & (BM_RAM - 1u)), 4);
    return v;
}

/* piece i is on the board: not only its slot in use (+0x157) and its place
 * known (+0x94), which a killed piece keeps, but the game's own flag, the
 * one its rules ask (+0x98 bit 0) */
static inline int bm_on(const uint8_t *ram, int i)
{
    const uint32_t p = BM_PIECES + BM_SIZE * (uint32_t)i;
    return ram[p + 0x157u] && (int8_t)ram[p + 0x95u] >= 0 && (ram[p + 0x98u] & 1u);
}

/* it is a monster (or a Symbol), not a capsule still (its record's +16 bit 3) */
static inline int bm_summoned(const uint8_t *ram, int i)
{
    const uint32_t rec = bm_u32(ram, BM_PIECES + BM_SIZE * (uint32_t)i + 0x150u);
    return rec >= 0x100000u && rec < BM_RAM - 32u && !(ram[rec + 16u] & 8u);
}

/* piece i, the player's, can take no command more in the player's turn: it
 * is done for this turn (its record's +17 bit 0), or it costs more AP
 * (+0x160) than are left (the rule of 00396ac0, "No more of your pieces can
 * accept commands!"). Before the first turn's AP are given, none */
static inline int bm_spent(const uint8_t *ram, int i)
{
    if (i >= 16 || ram[0x48ff30u])                  /* whose turn: 0 the player's */
        return 0;
    const uint32_t p = BM_PIECES + BM_SIZE * (uint32_t)i, rec = bm_u32(ram, p + 0x150u);
    if (rec < 0x100000u || rec >= BM_RAM - 32u)
        return 0;
    const int ap = ram[0x4906a8u] | ram[0x4906a9u] << 8;
    return (ram[rec + 17u] & 1u) || (ap && (ram[p + 0x160u] | ram[p + 0x161u] << 8) > ap);
}

/* the quarter the 3D view is turned by (view 0 of the views' manager), which
 * is the way the D-pad's up goes: 0 row-1, 1 column+1, 2 row+1, 3 column-1.
 * The view looks along a diagonal of the board, each a quarter of its own (L2
 * one more, R2 one less), and while a move is chosen along the rows, up or
 * down (0, 2): so a quarter reaches from 22 degrees before its diagonal to 22
 * after its axis. -1 no such view */
static inline int bm_quarter(const uint8_t *ram)
{
    const uint32_t m = bm_u32(ram, 0x004877f0u);
    const uint32_t v = m >= 0x100000u && m < BM_RAM - 64u ? bm_u32(ram, m) : 0;
    float f[3];
    if (v < 0x100000u || v >= BM_RAM - 128u)
        return -1;
    memcpy(f, ram + v + 84u, sizeof f);
    /* turned on by 22.5 degrees, a quarter is where the signs are */
    const float x = 0.9239f * f[0] + 0.3827f * f[2], z = 0.9239f * f[2] - 0.3827f * f[0];
    if (!(x * x + z * z > 0.02f))
        return -1;
    return z < 0.0f ? x > 0.0f : 3 - (x > 0.0f);
}

/* a point of a w x h board (in squares) on its map turned by quarter q, and
 * back; the map is h x w for the odd ones */
static inline void bm_turn(int q, float w, float h, float *x, float *y)
{
    const float c = *x, r = *y;
    *x = q == 0 ? c : q == 1 ? r : q == 2 ? w - c : h - r;
    *y = q == 0 ? r : q == 1 ? w - c : q == 2 ? h - r : c;
}
static inline void bm_turn_back(int q, float w, float h, float *x, float *y)
{
    const float a = *x, b = *y;
    *x = q == 0 ? a : q == 1 ? w - b : q == 2 ? w - a : b;
    *y = q == 0 ? b : q == 1 ? a : q == 2 ? h - b : h - a;
}

/* its square, 0 if it is outside a w x h board */
static inline int bm_at(const uint8_t *ram, int i, int w, int h, int *c, int *r)
{
    float x, z;
    memcpy(&x, ram + BM_PIECES + BM_SIZE * (uint32_t)i + 0x20u, 4);
    memcpy(&z, ram + BM_PIECES + BM_SIZE * (uint32_t)i + 0x28u, 4);
    if (!(x > 0.0f && x < 10.0f * (float)w && z > 0.0f && z < 10.0f * (float)h))
        return 0;
    *c = (int)(x * 0.1f);
    *r = (int)(z * 0.1f);
    return 1;
}

/* what the terrain of square q allows (0036be80, 0036bec0, 0036bf10):
 * bit 0 to stand there, 1 to reach over it, 2 to pass it with a pattern
 * square's flag 0x80 */
static inline unsigned bm_terrain(const uint8_t *ram, const uint8_t *q)
{
    const uint32_t t = 0x00421610u + 2u * q[1];
    const uint32_t k = (uint32_t)(ram[t] | ram[t + 1u] << 8) + q[0];
    return ram[(0x00421630u + 4u * k) & (BM_RAM - 1u)];
}

/* the squares piece i can go to (BM_MOVE) or attack (BM_ATTACK) from where
 * it stands, or'ed into out[w * h]: 00362380 and 00362bf0, which mark them
 * for the player's piece. A pattern (+0x172 the move's, +0x173 the
 * attack's) is a list of 4 bytes: column and row from the piece (the row
 * away from its owner), flags (0x40 a square of its own, 0x80 passed by the
 * terrain's bit 2), and the one that must be open before it (0xff none) */
static inline void bm_range(const uint8_t *ram, const uint8_t *sq, int w, int h, int i,
                            unsigned what, uint8_t *out)
{
    const uint32_t p = BM_PIECES + BM_SIZE * (uint32_t)i;
    const uint32_t kind = ram[p + (what == BM_MOVE ? 0x172u : 0x173u)];
    const uint32_t list = bm_u32(ram, 0x00417050u + 4u * kind);
    const int n = ram[0x004170b0u + kind], foe = i < 16 ? 16 : 0, dir = i < 16 ? -1 : 1;
    uint8_t open[256] = { 0 }, held[40 * 40 / 8] = { 0 };
    int c0, r0, c, r;
    if (kind >= 24u || list < 0x100000u || list >= BM_RAM - 1024u || w * h > 40 * 40 ||
        !bm_at(ram, i, w, h, &c0, &r0))
        return;
    for (int k = foe; k < foe + 16; k++)        /* the other side is in the way */
        if (bm_on(ram, k) && bm_at(ram, k, w, h, &c, &r))
            held[(r * w + c) >> 3] |= (uint8_t)(1u << ((r * w + c) & 7));
    for (int k = 0; k < n; k++) {
        const uint8_t *e = ram + list + 4u * (uint32_t)k;
        c = c0 + (int8_t)e[0];
        r = r0 + dir * (int8_t)e[1];
        if (c < 0 || c >= w || r < 0 || r >= h)
            continue;
        const int at = r * w + c, there = held[at >> 3] >> (at & 7) & 1;
        const uint8_t *q = sq + 16 * at;
        const unsigned t = bm_terrain(ram, q);
        /* (asked again each time: a square may open itself) */
#define BM_BEFORE (e[3] == 0xff || open[e[3]])
        if (((t & 1u) || (what == BM_ATTACK && (q[3] & 1u))) && BM_BEFORE &&
            (!there || what == BM_ATTACK)) {
            if (!there)                 /* (attacked, not passed) */
                open[k] = 1;
            if (e[2] & 0x40u)
                out[at] |= (uint8_t)what;
        }
        if ((t & 2u) && !there && BM_BEFORE)
            open[k] = 1;
        if ((e[2] & 0x80u) && BM_BEFORE && (t & 4u))
            open[k] = 1;
#undef BM_BEFORE
    }
}

#endif
