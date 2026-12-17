/*
 * The game's keyframe animations of single values and colours, in C
 * (ps2rt/hle_funcs.txt). As in hle_scene.c: the same memory accesses that
 * others can see, the same calls, the loops' cycles counted as the
 * originals do; the scratch registers and the stack below sp are not as the
 * originals leave them.
 *
 * track: +8 a list of the keys' times (64 bits), +16 its end, +24 what
 *   happens behind it (0 starts again, the last key going over into the
 *   first; 1 stops; 2 goes back and forth; 3 starts again), +32 its start,
 *   +48 a list of the keys' values
 */
#include "hle.h"
#include "hle_mem.h"

void f_0015db50(EECtx *ctx);
void f_0015f5d0(EECtx *ctx);    /* the last reference is gone */

struct keys {                   /* the time within the track, between */
    int64_t time, t0, t1;       /* two keys' times */
    u32 i0, i1;                 /* and their numbers */
};

static inline int64_t rd_time(EECtx *ctx, u32 a)
{
    RAM;
    return (int64_t)((uint64_t)RD(a + 4) << 32 | RD(a));
}

static inline int64_t mod(int64_t a, int64_t n)
{
    return a >= 0 && a < n ? a : a % n;
}

/* 0023cbf0; 0: not done (a track of no length) */
static int find_keys(EECtx *ctx, u32 track, int64_t t, struct keys *k)
{
    RAM;
    u32 l = RD(track + 8), mode = RD(track + 24), p = RD(l + 16);
    int32_t n = (int32_t)RD(l + 8);
    int64_t end = rd_time(ctx, track + 16), start = rd_time(ctx, track + 32);
    int64_t len = end - start, d;
    int back = 0;
    if (mode > 3 || n <= 0)
        return 0;
    if (mode == 1) {
        /* (the original's test for the end is without effect) */
        t = t < start ? start : t;
    } else {
        if (mode == 0)
            len++;
        if (len <= 0)
            return 0;
        d = t - start;
        if (mode == 2) {
            if (d < 0)
                d = -d;
            back = (int)(d / len) & 1;
            d = mod(d, len);
            if (back)
                d = len - d;
        } else {
            d = mod(d, len);
            if (d < 0)
                d += len;
        }
        t = start + d;
    }
    k->time = t;

    int32_t lo = 0, hi = n - 1, i = 0;
    int64_t at = 0;
    int same = 0;
    while (lo < hi) {
        LOOP;
        i = (lo + hi) >> 1;
        at = rd_time(ctx, p + 8 * (u32)i);
        if (t == at) {
            same = 1;
            break;
        }
        if (t < at)
            hi = i - 1;
        else
            lo = i + 1;
    }
    if (!same) {
        i = hi;
        at = rd_time(ctx, p + 8 * (u32)i);
        if (t == at) {
            same = 1;
        } else if (t < at && hi > 0) {
            i = hi - 1;
            at = rd_time(ctx, p + 8 * (u32)i);
        }
    }
    k->i0 = (u32)i;
    k->t0 = at;
    int32_t j = i + 1;
    if (mode != 1 && same) {
        k->i1 = (u32)i;
        k->t1 = at;
        return 1;
    }
    if (j >= n) {
        if (mode == 0) {
            j %= n;
        } else if (mode == 1) {
            j = i;
        } else if (mode == 2 && !back) {
            j = i - 1;
        } else {
            k->i1 = mode == 2 ? (u32)i : 0u;
            k->t1 = end;
            return 1;
        }
    }
    k->i1 = (u32)j;
    k->t1 = rd_time(ctx, p + 8 * (u32)j);
    return 1;
}

void hle_0023cbf0(EECtx *ctx)
{
    RAM;
    struct keys k;
    if (!find_keys(ctx, ctx->r[4].w[0], ctx->r[5].sd[0], &k)) {
        orig_0023cbf0(ctx);
        return;
    }
    WRD(ctx->r[6].w[0], (uint64_t)k.time);
    WR(ctx->r[7].w[0], k.i0);
    WRD(ctx->r[8].w[0], (uint64_t)k.t0);
    WR(ctx->r[9].w[0], k.i1);
    WRD(ctx->r[10].w[0], (uint64_t)k.t1);
}

static float to_float(EECtx *ctx, int64_t v)
{
    ctx->r[4].sd[0] = v;
    hle_002a5f60(ctx);
    return ctx->f[0].f;
}

/* how far the time is from the first key to the second */
static float part(EECtx *ctx, const struct keys *k)
{
    float a = to_float(ctx, k->time - k->t0);
    return ee_fdiv(a, to_float(ctx, k->t1 - k->t0));
}

static inline void between(EECtx *ctx, u32 to, u32 a, u32 b, float by)
{
    RAM;
    ee_f32 x, y;
    x.u = RD(a);
    y.u = RD(b);
    x.f = ee_fadd(x.f, ee_fmul(by, ee_fsub(y.f, x.f)));
    WR(to, x.u);
}

/* 0023d600: object a0 (+24 the track, +8 the colour now) at the time a1 */
void hle_0023d600(EECtx *ctx)
{
    RAM;
    u32 o = ctx->r[4].w[0], track = RD(o + 24);
    struct keys k;
    if (!track) {
        RET(0);
        return;
    }
    if (!find_keys(ctx, track, ctx->r[5].sd[0], &k)) {
        orig_0023d600(ctx);
        return;
    }
    u32 v = RD(RD(track + 48) + 16), a = v + 16 * k.i0, b = v + 16 * k.i1;
    if (k.t0 == k.t1) {
        for (u32 i = 0; i < 16; i += 4)
            WR(o + 8 + i, RD(a + i));
    } else {
        float by = part(ctx, &k);
        for (u32 i = 0; i < 16; i += 4)
            between(ctx, o + 8 + i, a + i, b + i, by);
    }
    RET(1);
}

/* 0023c820: the same for one value; its track is at +12 */
void hle_0023c820(EECtx *ctx)
{
    RAM;
    u32 o = ctx->r[4].w[0], track = RD(o + 12);
    struct keys k;
    if (!track) {
        RET(0);
        return;
    }
    if (!find_keys(ctx, track, ctx->r[5].sd[0], &k)) {
        orig_0023c820(ctx);
        return;
    }
    u32 v = RD(RD(track + 48) + 16);
    between(ctx, o + 8, v + 4 * k.i0, v + 4 * k.i1, part(ctx, &k));
    RET(1);
}

static inline u32 method(EECtx *ctx, u32 o, u32 vt)
{
    RAM;
    return RD(RD(o) + vt);
}

static void unref(EECtx *ctx, u32 o)
{
    RAM;
    if (!o)
        return;
    u32 n = RD(o + 4) - 1;
    WR(o + 4, n);
    if (EE_UNLIKELY((n & 0x7FFFFFu) == 0)) {
        ARG(1, o);
        f_0015f5d0(ctx);
    }
}

/* 0023c4b0: animation a0 of a field (+8 the object, +12 the field, +24
 * where the values come from) at the time a1 */
void hle_0023c4b0(EECtx *ctx)
{
    RAM;
    u32 o = ctx->r[4].w[0], x, t, u;
    uint64_t time = ctx->r[5].d[0];
    ARG(1, RD(o + 24));
    ee_call_indirect(ctx, method(ctx, RD(o + 24), 84));
    x = RESULT;                 /* the field of the source with the value */
    if (x)
        WR(x + 4, RD(x + 4) + 1);
    t = hle_type_of(ctx, RD(o + 12));
    u = hle_type_of(ctx, x);
    while (u) {                 /* 0015de80: is its type one of t's? */
        LOOP;
        if (u == t)
            break;
        u = RD(u + 56);
    }
    if (!u) {
        unref(ctx, x);
        RET(0);
        return;
    }
    ARG(1, RD(o + 24));
    ctx->r[5].d[0] = time;
    ee_call_wide(ctx, method(ctx, RD(o + 24), 88));
    ARG(1, RD(o + 12));
    ARG(2, RD(o + 8));
    ARG(3, RD(o + 24) + RD(x + 8));
    ee_call_indirect(ctx, method(ctx, RD(o + 12), 88));
    if (!RD(0x004742e0u)) {
        ARG(1, RD(0x0046f920u));
        ARG(2, 0x0043aec0u);
        f_0015db50(ctx);
        WR(0x004742e0u, RESULT);
    }
    u32 then = RD(RD(o + 12) + RD(RD(0x004742e0u) + 8));
    if (then) {
        ARG(1, RD(o + 8));
        ee_call_indirect(ctx, then);
    }
    unref(ctx, x);
    RET(1);
}

/*
 * 0022d8e0: a keyframe path's matrix at a time, into out. The scene is
 * walked once a view (three times a picture in a battle), and each walk
 * asks every path again at the same time: what it answered last is kept.
 * The answer depends on the time, the object's fields and the keys, which
 * are the files' data and do not change. One that moved the object's place
 * in the keys ([path+40]), or that took loops, is not kept: the next ask
 * would not do the same.
 */
#define PATH_WORDS  22          /* [path+8] to [path+95] */

struct path_kept {
    u32 path, time[2];
    u32 field[PATH_WORDS];
    u32 out[16];
};

#ifdef PATH_CHECK               /* each answer against the original's */
#include <stdio.h>
#include <string.h>
static unsigned long path_hits, path_asks, path_bad;
static void path_check(EECtx *ctx, const struct path_kept *k, u32 path,
                       u32 out)
{
    uint64_t c = rt_cycles;
    orig_0022d8e0(ctx);
    if (c != rt_cycles || memcmp(k->out, ctx->ram + out, 64) ||
        memcmp(k->field, ctx->ram + path + 8, sizeof k->field) ||
        RESULT != 1)
        path_bad++;
    path_hits++;
}
#endif

void hle_0022d8e0(EECtx *ctx)
{
    static struct path_kept kept[512];
    RAM;
    u32 path = ctx->r[4].w[0], out = ctx->r[5].w[0];
    u32 t0 = ctx->r[6].w[0], t1 = ctx->r[6].w[1], i;
    struct path_kept *k = &kept[path * 0x9E3779B1u >> 23];

#ifdef PATH_CHECK
    if (++path_asks % 20000 == 0)
        printf("paths: %lu asked, %lu kept, %lu bad\n", path_asks,
               path_hits, path_bad);
#endif
    if (k->path == path && k->time[0] == t0 && k->time[1] == t1) {
        for (i = 0; i < PATH_WORDS; i++)
            if (RD(path + 8 + 4 * i) != k->field[i])
                break;
        if (i == PATH_WORDS) {
#ifdef PATH_CHECK
            path_check(ctx, k, path, out);
            return;
#endif
            for (i = 0; i < 16; i++)
                WR(out + 4 * i, k->out[i]);
            RET(1);
            return;
        }
    }

    uint64_t cycles = rt_cycles;
    u32 place = RD(path + 40);
    k->path = 0;
    orig_0022d8e0(ctx);
    if (rt_cycles != cycles || RD(path + 40) != place)
        return;
    k->path = path;
    k->time[0] = t0;
    k->time[1] = t1;
    for (i = 0; i < PATH_WORDS; i++)
        k->field[i] = RD(path + 8 + 4 * i);
    for (i = 0; i < 16; i++)
        k->out[i] = RD(out + 4 * i);
}
