/*
 * Small functions of the game's drawing that run hundreds of times a vsync,
 * in C (ps2rt/hle_funcs.txt): the state stacks' reset, the search for room
 * in the GS's memory, a matrix into the packet, a material. As in
 * hle_scene.c: the same memory accesses that others can see, the same
 * calls, the loops' cycles counted as the originals do; the scratch
 * registers and the stack below sp are not as the originals leave them.
 */
#include "hle.h"
#include "hle_mem.h"
#include "qcpy.h"

void f_002017f0(EECtx *ctx);    /* the stacks found by key are emptied */
void f_00244560(EECtx *ctx);    /* a full packet buffer is sent: by path 3 */
void f_00244ed0(EECtx *ctx);    /* and by VIF1 */
void f_00250b40(EECtx *ctx);

#define G_BY_PATH3  0x0047a4d0u
#define G_PACKET    0x0047a5a4u     /* -> +48 the next quadword, +40 the limit */

/* 002002c0: the set of state stacks s (hle_scene.c) as new: each stack
 * (00200290) empty, its default taken as sent */
void hle_002002c0(EECtx *ctx)
{
    RAM;
    u32 s = ctx->r[4].w[0];
    for (u32 i = 0; (int32_t)i < (int32_t)RD(s + 12); i++) {
        LOOP;
        u32 st = RD(RD(RD(s + 16) + 16) + 4 * i);
        WR(st + 8, 0);
        WR(st + 24, ~0u);
        WR(st + 36, RD(st + 20));
        WRB(st + 32, 0);
        WRB(st + 40, 0);
        WR(st + 48, 0);
    }
    WR(RD(s + 24) + 8, 0);
    WR(RD(s + 28) + 8, 0);
    ARG(1, s);
    f_002017f0(ctx);
    WR(RD(s + 44) + 8, 0);
    WR(RD(s + 64) + 20, 0);
}

/* 0025f2c0: where in the GS's memory there is room for texture t behind a
 * block that may go, all of those in between too: into [at], with the
 * latest time one of them was used into [when] (if given). The search goes
 * round the list once, from the block after the last one found. Returns
 * the block.
 * block: +8 the time, +24 the next, +56 its place, +64 its size, +70 what
 *   it is (7 bits: 0 and 5 free, 4 may be taken if `only_free` is 0), +72
 *   locked; texture: +64 its size, +68 its alignment - 1 */
static inline int may_go(EECtx *ctx, u32 b, u32 only_free)
{
    RAM;
    if (RDB(b + 72))
        return 0;
    u32 kind = RDB(b + 70) & 0x7fu;
    return kind == 5 || kind == 0 || (!only_free && kind == 4);
}

static inline int64_t time_of(EECtx *ctx, u32 b)
{
    RAM;
    return (int64_t)((uint64_t)RD(b + 12) << 32 | RD(b + 8));
}

void hle_0025f2c0(EECtx *ctx)
{
    RAM;
    u32 t = ctx->r[4].w[0], at = ctx->r[5].w[0], only_free = ctx->r[6].w[0];
    u32 when = ctx->r[7].w[0];
    u32 size = RDH(t + 64) & 0xffffu, align = RDH(t + 68) & 0xffffu;
    u32 b = RD(0x0047d6c8u), end = 0;
    int64_t last = 0;
    for (int pass = 0; pass < 2; pass++) {
        LOOP;
        while (b != end) {
            LOOP;
            if (may_go(ctx, b, only_free)) {
                u32 from = RD(b + 56), to = from + (RDH(b + 64) & 0xffffu);
                u32 n = RD(b + 24);
                from = (from + align) & ~align;
                last = time_of(ctx, b);
                while (n && may_go(ctx, n, only_free) &&
                       (int32_t)to < (int32_t)(from + size)) {
                    LOOP;
                    int64_t w = time_of(ctx, n);
                    if (last < w)
                        last = w;
                    to += RDH(n + 64) & 0xffffu;
                    n = RD(n + 24);
                }
                if ((int32_t)to >= (int32_t)(from + size)) {
                    WR(at, from);
                    break;
                }
            }
            b = RD(b + 24);
        }
        if (RD(at) != ~0u)
            break;
        b = RD(0x0047d6c0u);
        end = RD(0x0047d6c8u);
    }
    if (when)
        WRD(when, (uint64_t)last);
    RET(b);
}

/* 002515f0: the 4x4 matrix m, of kind k, into the packet; the kinds'
 * headers are in a table. Some are kept too, and which need work marked */
#define G_MARKS     0x0047c660u

void hle_002515f0(EECtx *ctx)
{
    RAM;
    u32 k = ctx->r[4].w[0], m = ctx->r[5].w[0];
    u32 b = RD(G_PACKET), p = RD(b + 48);
    /* (3 is scaled by a constant) */
    if (k == 3 || k > 5 || ((p | m) & 15u) || p > EE_RAM_SIZE - 96u ||
        m > EE_RAM_SIZE - 64u) {
        orig_002515f0(ctx);
        return;
    }
    static const u32 head[7] = { 0x003f9380u, 0x003f9384u, 0x003f9388u,
                                 0x003f938cu, 0x003f9398u, 0x003f9370u,
                                 0x0047c6b0u };
    WRH(0x003f9390u, (uint16_t)RDH(0x003f9360u + 2 * k));
    for (u32 i = 0; i < 7; i++)
        WR(p + 4 * i, RD(head[i]));
    WR(p + 28, RD(0x003f9390u));
    qcpy(ram + p + 32, ram + m, 64);
    p += 96;
    WR(b + 48, p);
    if (p >= RD(b + 40)) {
        ARG(1, 1);
        if (RD(G_BY_PATH3))
            f_00244560(ctx);
        else
            f_00244ed0(ctx);
    }
    if (k == 2) {
        qcpy(ram + 0x003f91c0u, ram + m, 64);
        WR(G_MARKS, RD(G_MARKS) & ~3u);
    } else if (k >= 4) {
        WR(G_MARKS, RD(G_MARKS) | 8u);
    } else if (k == 0) {
        WR(G_MARKS, RD(G_MARKS) | 15u);
        qcpy(ram + 0x0047c670u, ram + m, 64);
        ARG(1, -1);
        f_00250b40(ctx);
    }
    WR(0x0047cbc8u, 1);
}

/* 001ba820: the material [o+1344]: ambient, diffuse, specular, emissive,
 * shininess; counters of the ones set again to what they are */
static inline void same4(EECtx *ctx, u32 a, u32 b, u32 count)
{
    RAM;
    ee_f32 x, y;
    for (u32 i = 0; i < 16; i += 4) {
        x.u = RD(a + i);
        y.u = RD(b + i);
        if (!(x.f == y.f))
            return;
    }
    WR(count, RD(count) + 1);
}

static inline void copy4(EECtx *ctx, u32 to, u32 from)
{
    RAM;
    for (u32 i = 0; i < 16; i += 4)
        WR(to + i, RD(from + i));
}

void hle_001ba820(EECtx *ctx)
{
    RAM;
    u32 o = ctx->r[4].w[0], a1 = ctx->r[5].w[0], a2 = ctx->r[6].w[0];
    u32 a3 = ctx->r[7].w[0], a4 = ctx->r[8].w[0], m = RD(o + 1344), k;
    ee_f32 x;
    same4(ctx, m + 20, a2, 0x00471f68u);
    same4(ctx, m + 4, a1, 0x00471f6cu);
    same4(ctx, m + 52, a4, 0x00471f70u);
    same4(ctx, m + 36, a3, 0x00471f74u);
    x.u = RD(m + 68);
    if (x.f == ctx->f[12].f)
        WR(0x00471f78u, RD(0x00471f78u) + 1);
    copy4(ctx, m + 20, a2);
    copy4(ctx, m + 4, a1);
    copy4(ctx, m + 52, a4);
    copy4(ctx, m + 36, a3);
    WR(m + 68, ctx->f[12].u);
    /* bit 0: the fourth is not black; bit 1: that has changed */
    u32 was = RD(m + 72), is = was & ~1u;
    for (k = 0; k < 12; k += 4) {
        x.u = RD(a3 + k);
        if (x.f != 0.0f)
            is = was | 1u;
    }
    WR(m + 72, is == was ? is : is | 2u);
    /* 001bae20: the library's current one; 0024e780, 0024e740 */
    u32 n = 0x0047c5a8u, cur = m + 4;
    uint64_t c = ((uint64_t)RD(n + 4) << 32 | RD(n)) + 1;
    WRD(n, c);
    if (RD(cur + 68) & 2u) {
        WR(0x003f92e0u, 1);
        WR(cur + 68, RD(cur + 68) & ~2u);
    }
    WR(0x0047c600u + 4 * RD(m), cur);
    WR(0x003f94d8u, RD(0x003f94d8u) | 4u);
    ARG(1, 0x0047c580u);
    ARG(2, RD(o + 1344) + 80);
    ARG(3, 16);
    hle_0029ba08(ctx);
    WR(0x003f94d8u, RD(0x003f94d8u) | 4u);
}

/* ---- More room for textures ----
 *
 * The game's textures share what the frame buffers leave of the GS's 4 MB:
 * 1.3 MB from block 0x2bc0 on. A battle's picture needs ~1.6 MB of them, a
 * few seconds of it ~2.1 MB, so the search for room (0025f2c0) goes round
 * that area twice a picture and nearly every texture has gone by the time
 * it is needed again: ~90 of 115 are sent anew each picture, of which 82 %
 * the picture before had sent too.
 *
 * Here the GS's memory is ours: it has 8 MB (gs.h), and the area may go on
 * to block rt.vram_end. The allocator finds its textures still there and
 * sends nothing. Block addresses then have 15 bits; the places the three
 * register writers below leave no room for the last one, it goes where
 * gs_internal.h (GS_TEX0_TBP) looks for it. (The transfer's, 0025d580, by
 * a patch of two constants: recomp.args. The mipmap writers, 0025c5c0 on,
 * are not changed: no run has called them, and the GPU back end makes its
 * own.) vram_end 0 or 0x4000: the PS2's memory, all as it was. */
#define G_CONTEXT   0x0047a9d0u     /* the GS context registers are set for */
#define G_GSREGS    0x0047c420u     /* -> the copy of the GS's registers */
#define G_TEXLIST   0x0047d6c0u     /* the first block of the texture area */
#define G_TEXEND    0x0047d640u     /* its end */

void hle_0025c070(EECtx *ctx)
{
    RAM;
    orig_0025c070(ctx);
    u32 b = RD(G_TEXLIST), end = RD(G_TEXEND);
    if (rt.vram_end <= end || rt.vram_end > 0x8000u)
        return;
    rt_log("textures: blocks %#x-%#x, not %#x\n", RD(b + 56), rt.vram_end, end);
    WRH(b + 64, (uint16_t)(rt.vram_end - RD(b + 56)));
    WR(G_TEXEND, rt.vram_end);
}

/* byte n of the context's TEX0 */
static inline u32 tex0_byte(EECtx *ctx, u32 n)
{
    RAM;
    return RD(G_GSREGS) + (RD(G_CONTEXT) ? 56u : 48u) + n;
}

static inline int high_place(u32 place)
{
    return place - 0x4000u < 0x4000u;
}

void hle_0025c270(EECtx *ctx)
{
    RAM;
    u32 t = ctx->r[4].w[0];
    orig_0025c270(ctx);
    /* (+44: a palette, 00240a10 was called for it) */
    if (t && !RD(t + 44) && high_place(RD(t + 56))) {
        u32 a = tex0_byte(ctx, 2);
        WRB(a, RDB(a) | 0x08u);     /* bit 19 */
    }
}

void hle_00240a10(EECtx *ctx)
{
    RAM;
    u32 t = RD(ctx->r[4].w[0] + 12);
    orig_00240a10(ctx);
    if (t && high_place(RD(t + 56))) {
        u32 a = tex0_byte(ctx, 6);
        WRB(a, RDB(a) | 0x20u);     /* bit 53 */
    }
}
