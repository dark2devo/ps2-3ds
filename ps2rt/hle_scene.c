/*
 * The walk over the game's scene graph and its stacks of drawing state, in
 * C (ps2rt/hle_funcs.txt): 28 % of the main thread in a battle (perf.md).
 *
 * Every node is visited by a function found through the table of the
 * traverser (by the node's kind, [node+24]); most push the node's states,
 * visit the children and pop them again. Compiled for the EE each such step
 * is a function of its own that saves up to nine quadwords, copies the same
 * few pointers through the stack and calls the next one. On the 3DS that
 * was bound by the instruction cache: the same few hundred lines of C here
 * are a small part of its size.
 *
 * Each function below does the original's memory accesses that others can
 * see, in its order, calls what it calls with the same arguments, and
 * counts its loops' cycles where it does (LOOP before each turn: the
 * compiler put a loop's test at its end, behind a jump). Not as the
 * original leaves them: the scratch registers and the stack below sp; the
 * stack pointer is not moved. The kept registers are not touched
 * (liveness.py lets the callers' needs through to the callees).
 *
 * Tested by the pictures: a PC run of 9800 vsyncs (a battle) draws the same
 * ones, at the same cycle.
 *
 * list: +4 references (23 bits), +8 count, +12 room, +16 -> the items
 * state stack: a list, and +20 the default, +24 an index that stands for
 *   the top (or -1), +28 called with what is popped, +32 and +40 marked as
 *   changed (one mark a consumer), +36 the state last sent, +48 the model
 *   it was last set for
 * the set of them (S): +8 changed, +16 the list of stacks, +20 their
 *   defaults, +24 and +28 the lists of the changed ones' numbers, +36 and
 *   +40 a sorted list of keys and the numbers for them, +68 -> the first
 *   number of each class
 * state: +8 its class (16 bits), +10 its number within it
 */
#include "rt.h"
#include "rt_hook.h"
#include "hle.h"
#include "ee_ops.h"

void f_0013a480(EECtx *ctx);    /* a list gets room for n, and count n */
void f_0015f5d0(EECtx *ctx);    /* the last reference is gone */
void f_001d97d0(EECtx *ctx);    /* a volume around another */
void f_0022af20(EECtx *ctx);    /* a pool of objects grows */

typedef uint32_t u32;

/* The addresses are pointers the game follows, all in RAM; the PC build
 * tests each. */
#ifdef __3DS__
#define RD(a)       ee_rd32_s(ram, a)
#define RDB(a)      ee_rd8_s(ram, a)
#define RDH(a)      ((u32)(int32_t)(int16_t)ee_rd16_s(ram, a))
#define WR(a, v)    ee_wr32_s(ram, a, v)
#define WRB(a, v)   ee_wr8_s(ram, a, v)
#define WRH(a, v)   ee_wr16_s(ram, a, v)
#define WRD(a, v)   ee_wr64_s(ram, a, v)
#else
#define RD(a)       ee_rd32(ctx, a)
#define RDB(a)      ee_rd8(ctx, a)
#define RDH(a)      ((u32)(int32_t)(int16_t)ee_rd16(ctx, a))
#define WR(a, v)    ee_wr32(ctx, a, v)
#define WRB(a, v)   ee_wr8(ctx, a, v)
#define WRH(a, v)   ee_wr16(ctx, a, v)
#define WRD(a, v)   ee_wr64(ctx, a, v)
#endif
#define RAM         uint8_t *const ram = ctx->ram; (void)ram
#define LOOP        EE_LOOP_HOOK(ctx)
#define SX(v)       ((uint64_t)(int64_t)(int32_t)(v))
#define ARG(n, v)   (ctx->r[3 + (n)].d[0] = SX(v))
#define RET(v)      (ctx->r[2].d[0] = SX(v))
#define RESULT      (ctx->r[2].w[0])

/* what the game's globals point to: the classes' numbers ([p+8]) and the
 * types' ids */
#define G_MATRIX    0x0046ee68u     /* the model matrix's class */
#define G_VIEW      0x0046ee18u     /* the view's matrix */
#define G_KIND_B    0x0046ebb0u     /* the states of node kinds 1-8 */
#define G_OFS_B     0x0046ebb8u
#define G_KIND_C    0x0046ec20u     /* and of 9-16 */
#define G_OFS_C     0x0046ec28u
#define G_T_KEYED   0x0046eef0u     /* type: a state found by its key */
#define G_T_NODE    0x00472df0u
#define G_T_BOX     0x00472720u     /* type: a box */
#define G_PLAIN     0x00473cb0u     /* the table without the view test */

/* ---- lists --------------------------------------------------------------- */

static __attribute__((noinline)) void list_grow(EECtx *ctx, u32 l, u32 n)
{
    ARG(1, l);
    ARG(2, n);
    ARG(3, 4);
    f_0013a480(ctx);
}

static void list_count(EECtx *ctx, u32 l, u32 n)
{
    RAM;
    if ((int32_t)n < 0)
        return;
    if ((int32_t)RD(l + 12) < (int32_t)n)
        list_grow(ctx, l, n);
    else
        WR(l + 8, n);
}

static inline void list_push(EECtx *ctx, u32 l, u32 v)
{
    RAM;
    u32 n = RD(l + 8);
    if (EE_LIKELY((int32_t)n < (int32_t)RD(l + 12)))
        WR(l + 8, n + 1);
    else
        list_grow(ctx, l, n + 1);
    WR(RD(l + 16) + 4 * n, v);
}

/* 0013a8e0 */
static void list_append(EECtx *ctx, u32 l, u32 n, u32 from)
{
    RAM;
    if ((int32_t)n <= 0)
        return;
    u32 c = RD(l + 8);
    list_count(ctx, l, c + n);
    ARG(1, RD(l + 16) + 4 * c);
    ARG(2, from);
    ARG(3, 4 * n);
    hle_0029ba08(ctx);
}

static inline void ref(EECtx *ctx, u32 o)
{
    RAM;
    if (o)
        WR(o + 4, RD(o + 4) + 1);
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

/* the place of x in the sorted list l, or -1 */
static u32 list_find(EECtx *ctx, u32 l, u32 x, u32 *turns)
{
    RAM;
    int32_t n = (int32_t)RD(l + 8), lo = 0, hi = n - 1;
    u32 p = RD(l + 16), k = 0;
    while (lo < hi) {
        int32_t mid = (lo + hi) >> 1;
        u32 v = RD(p + 4 * (u32)mid);
        k++;
        if (v < x)
            lo = mid + 1;
        else if (v > x)
            hi = mid - 1;
        else {
            *turns = k;
            return (u32)mid;
        }
    }
    *turns = k;
    return n && RD(p + 4 * (u32)lo) == x ? (u32)lo : ~0u;
}

/* k turns of a loop at once */
static inline void turns(EECtx *ctx, u32 k)
{
    if (EE_LIKELY(rt_cycles + k * RT_LOOP_CYCLES < rt_next_event)) {
        rt_cycles += k * RT_LOOP_CYCLES;
        return;
    }
    while (k--)
        LOOP;
}

/* ---- calls through pointers ----------------------------------------------- */

static u32 walk(EECtx *ctx, u32 fn, u32 o, u32 node);

/* vt: the method's place in the object's table of functions */
static inline u32 method(EECtx *ctx, u32 o, u32 vt)
{
    RAM;
    return RD(RD(o) + vt);
}

/* the type of an object ([table+80]). Nearly every class's method is
 *     lui at,H / jr ra / lw v0,L(at)
 * : remembered by its address, the load done here */
static u32 type_of(EECtx *ctx, u32 o)
{
    static struct { u32 fn, at; } seen[64];
    RAM;
    u32 fn = method(ctx, o, 80), h = (fn >> 4 ^ fn >> 10) & 63u;
    if (EE_UNLIKELY(seen[h].fn != fn)) {
        u32 a = RD(fn), b = RD(fn + 4), c = RD(fn + 8);
        seen[h].fn = fn;
        seen[h].at = a >> 16 == 0x3c01u && b == 0x03e00008u &&
                     c >> 16 == 0x8c22u
                     ? (a << 16) + (u32)(int32_t)(int16_t)c : 0;
    }
    if (EE_LIKELY(seen[h].at))
        return RD(seen[h].at);
    ARG(1, o);
    ee_call_indirect(ctx, fn);
    return RESULT;
}

/* ---- the stacks of states -------------------------------------------------- */

/* 00201ef0: stack st, number i of S, has changed */
static void state_changed(EECtx *ctx, u32 s, u32 st, u32 i)
{
    RAM;
    if (!RDB(st + 32)) {
        list_push(ctx, RD(s + 24), i);
        WRB(st + 32, 1);
    }
    if (!RDB(st + 40)) {
        list_push(ctx, RD(s + 28), i);
        WRB(st + 40, 1);
    }
    WRB(s + 8, 1);
}

static inline u32 state_first(EECtx *ctx, u32 s, u32 class)
{
    RAM;
    return RD(RD(s + 68) + 4 * class);
}

static inline u32 state_stack(EECtx *ctx, u32 s, u32 i)
{
    RAM;
    return RD(RD(RD(s + 16) + 16) + 4 * i);
}

static inline u32 state_number(EECtx *ctx, u32 s, u32 o)
{
    RAM;
    return RDH(o + 10) + state_first(ctx, s, RDH(o + 8));
}

/* what stands for a stack: the item it says, its last, or the default */
static inline u32 state_top(EECtx *ctx, u32 st)
{
    RAM;
    int32_t k = (int32_t)RD(st + 24);
    if (k < 0) {
        k = (int32_t)RD(st + 8) - 1;
        if (k == -1)
            return RD(st + 20);
    }
    return RD(RD(st + 16) + 4 * (u32)k);
}

/* 00201a90 */
static void state_push(EECtx *ctx, u32 s, u32 o)
{
    u32 i = state_number(ctx, s, o), st = state_stack(ctx, s, i);
    list_push(ctx, st, o);
    state_changed(ctx, s, st, i);
}

static void state_pop_number(EECtx *ctx, u32 s, u32 i)
{
    RAM;
    u32 st = state_stack(ctx, s, i), done = RD(st + 28);
    if (done) {
        ARG(1, RD(RD(st + 16) + 4 * RD(st + 8) - 4));
        ARG(2, RD(s + 48));
        ee_call_indirect(ctx, done);
    }
    WR(st + 8, RD(st + 8) - 1);
    state_changed(ctx, s, st, i);
}

/* 00201b60 */
static void state_pop(EECtx *ctx, u32 s, u32 o)
{
    state_pop_number(ctx, s, state_number(ctx, s, o));
}

/* 00201120: a state whose stack is found by its key [o+16]; held: until
 * popped it stands for the stack */
static void keyed_push(EECtx *ctx, u32 s, u32 o, u32 held)
{
    RAM;
    u32 x = RD(o + 16), k;
    if (!x)
        return;
    if (RDB(s + 60) == 1) {
        list_push(ctx, RD(s + 44), o);
        return;
    }
    u32 at = list_find(ctx, RD(s + 36), x, &k);
    if (at == ~0u) {                    /* a new key */
        ARG(1, s);
        ARG(2, o);
        ARG(3, held);
        orig_00201120(ctx);
        return;
    }
    turns(ctx, k);
    u32 i = RD(RD(RD(s + 40) + 16) + 4 * at) +
            state_first(ctx, s, RDH(o + 8));
    u32 st = state_stack(ctx, s, i);
    if (held && (int32_t)RD(st + 24) < 0)
        WR(st + 24, RD(st + 8));
    list_push(ctx, st, o);
    state_changed(ctx, s, st, i);
}

/* 002014d0 */
static void keyed_pop(EECtx *ctx, u32 s, u32 o, u32 held)
{
    RAM;
    u32 x = RD(o + 16), k;
    if (!x)
        return;
    if (RDB(s + 60) == 1) {
        ARG(1, s);
        ARG(2, o);
        ARG(3, held);
        orig_002014d0(ctx);
        return;
    }
    u32 at = list_find(ctx, RD(s + 36), x, &k);
    turns(ctx, k);
    if (at == ~0u)
        return;
    u32 i = RD(RD(RD(s + 40) + 16) + 4 * at) +
            state_first(ctx, s, RDH(o + 8));
    if (!held) {
        state_pop_number(ctx, s, i);
        return;
    }
    u32 st = state_stack(ctx, s, i), done = RD(st + 28);
    u32 top = RD(RD(st + 16) + 4 * RD(st + 8) - 4);
    if (done && top == o) {
        ARG(1, top);
        ARG(2, RD(s + 48));
        ee_call_indirect(ctx, done);
    }
    u32 n = RD(st + 8) - 1;
    WR(st + 8, n);
    if (n == RD(st + 24))
        WR(st + 24, ~0u);
    state_changed(ctx, s, st, i);
}

/* 00200c80: the changed stacks' states after the items of out */
static void state_collect(EECtx *ctx, u32 s, u32 out)
{
    RAM;
    u32 had = RD(out + 8), n = RD(RD(s + 24) + 8), k = 0, d;
    if (!RDB(s + 60)) {
        list_count(ctx, out, n + had);
        d = RD(out + 16) + 4 * had;
    } else {
        u32 m = RD(RD(s + 44) + 8);
        list_count(ctx, out, n + had + m);
        u32 from = RD(RD(s + 44) + 16);
        d = RD(out + 16) + 4 * had;
        for (; (int32_t)k < (int32_t)m; k++) {
            LOOP;
            WR(d + 4 * k, RD(from + 4 * k));
        }
        WR(RD(s + 44) + 8, 0);
    }
    u32 nums = RD(RD(s + 24) + 16), stacks = RD(RD(s + 16) + 16);
    for (u32 i = 0; (int32_t)i < (int32_t)n; i++) {
        LOOP;
        u32 st = RD(stacks + 4 * RD(nums + 4 * i));
        u32 top = state_top(ctx, st);
        WRB(st + 32, 0);
        if (top != RD(st + 36)) {
            WR(d + 4 * k++, top);
            WR(st + 36, top);
        }
    }
    list_count(ctx, out, k + had);
    WR(RD(s + 24) + 8, 0);
}

/* two lists change places: the original does it with six changes of their
 * reference counts, which end where they began */
static inline void swap_lists(EECtx *ctx, u32 a, u32 b)
{
    RAM;
    u32 x = RD(a);
    WR(a, RD(b));
    WR(b, x);
}

/* 00200e80: the changed stacks that are not at their default, as out's
 * items and as [s+28], the changed list (those that are lose their mark) */
static void state_flush(EECtx *ctx, u32 s, u32 out)
{
    RAM;
    WR(out + 8, 0);
    u32 n = RD(RD(s + 28) + 8), k = 0;
    list_count(ctx, RD(s + 32), n);
    list_count(ctx, out, n);
    u32 tops = RD(out + 16), from = RD(RD(s + 28) + 16);
    u32 to = RD(RD(s + 32) + 16), stacks = RD(RD(s + 16) + 16);
    for (u32 i = 0; (int32_t)i < (int32_t)n; i++) {
        LOOP;
        u32 num = RD(from + 4 * i), st = RD(stacks + 4 * num);
        u32 top = state_top(ctx, st);
        if (top != RD(st + 20)) {
            WR(to + 4 * k, num);
            WR(tops + 4 * k++, top);
        } else {
            WRB(st + 40, 0);
        }
    }
    list_count(ctx, out, k);
    list_count(ctx, RD(s + 32), k);
    swap_lists(ctx, s + 28, s + 32);
    WRB(s + 8, 0);
}

/* ---- the walk --------------------------------------------------------------- */

static u32 children(EECtx *ctx, u32 o, u32 node);

static inline u32 by_table(EECtx *ctx, u32 table, u32 o, u32 node)
{
    RAM;
    return walk(ctx, RD(RD(table + 16) + 4 * RD(node + 24)), o, node);
}

/* 0022ea60: a node visited: 1 and 2 stop the visits of its siblings */
static u32 visit(EECtx *ctx, u32 o, u32 node)
{
    RAM;
    if (RDB(o + 8)) {
        ARG(1, o);
        ARG(2, node);
        ee_call_indirect(ctx, RD(o + 12));
        u32 r = RESULT;
        if (r) {
            if (r != 2)
                return 0;
            u32 t = RD(G_T_NODE);
            if (type_of(ctx, node) != t)
                return children(ctx, o, node) == 2 ? 2 : 0;
        }
    }
    return by_table(ctx, RD(o + 28), o, node);
}

/* 0022ed40 */
static u32 children(EECtx *ctx, u32 o, u32 node)
{
    RAM;
    u32 l = RD(node + 28);
    if (!l)
        return 0;
    u32 p = RD(l + 16), end = p + 4 * RD(l + 8);
    for (; p < end; p += 4) {
        LOOP;
        u32 r = visit(ctx, o, RD(p));
        if (r == 1)
            return 0;
        if (r == 2)
            return 2;
    }
    return 0;
}

/* 00209de0: a node with states */
static u32 walk_states(EECtx *ctx, u32 o, u32 node)
{
    RAM;
    u32 l = RD(node + 32), s = RD(o + 52);
    u32 p = RD(l + 16), end = p + 4 * RD(l + 8);
    for (; p < end; p += 4) {
        LOOP;
        state_push(ctx, s, RD(p));
    }
    if (RDB(node + 36)) {
        u32 out = RD(o + 64);
        WR(out + 8, 0);                 /* (00200e70) */
        state_collect(ctx, RD(o + 52), out);
        u32 to = RD(RD(RD(o + 68) + 8) + 12);
        out = RD(o + 64);
        list_append(ctx, to, RD(out + 8), RD(out + 16));
    }
    u32 r = children(ctx, o, node);
    if (p) {
        u32 first = RD(l + 16);
        for (p -= 4; p >= first; p -= 4) {
            LOOP;
            state_pop(ctx, s, RD(p));
        }
    }
    return r == 2 ? 2 : 0;
}

/* 0020aa80: with states found by key */
static u32 walk_keyed(EECtx *ctx, u32 o, u32 node)
{
    RAM;
    int32_t n = (int32_t)RD(RD(node + 32) + 8);
    for (int32_t i = 0; i < n; i++) {
        LOOP;
        keyed_push(ctx, RD(o + 52),
                   RD(RD(RD(node + 32) + 16) + 4 * (u32)i), 0);
    }
    children(ctx, o, node);
    for (int32_t i = n - 1; i >= 0; i--) {
        LOOP;
        keyed_pop(ctx, RD(o + 52),
                  RD(RD(RD(node + 32) + 16) + 4 * (u32)i), 0);
    }
    return 0;
}

static void mul_matrix(EECtx *ctx, u32 to, u32 a, u32 b)
{
    ARG(1, to);
    ARG(2, a);
    ARG(3, b);
    hle_001d9b90(ctx);
}

/* the next object of a pool; make: what makes one */
static u32 pool_next(EECtx *ctx, u32 pool, u32 make)
{
    RAM;
    if ((int32_t)RD(pool + 20) >= (int32_t)RD(pool + 8)) {
        ARG(1, pool);
        ARG(2, make);
        f_0022af20(ctx);
    }
    u32 n = RD(pool + 20);
    WR(pool + 20, n + 1);
    return RD(RD(pool + 16) + 4 * n);
}

/* 00208a10, 00209080: a node with a matrix ([node+32]). Its kind says
 * which: 0 the model's, 1-8 and 9-16 those of two other classes, by
 * number. The product with the one on its stack is pushed. */
struct matrix_kind {
    u32 class;      /* -> [+8] its class */
    u32 number;     /* within it */
    u32 ofs;        /* -> [+8] where its state has the matrix; 0: +12 */
};

static struct matrix_kind kind_of(u32 k)
{
    struct matrix_kind m = { G_MATRIX, 0, 0 };
    if (k - 9u < 8u) {
        m.class = G_KIND_C;
        m.number = k - 9;
        m.ofs = G_OFS_C;
    } else if (k) {
        m.class = G_KIND_B;
        m.number = k - 1;
        m.ofs = G_OFS_B;
    }
    return m;
}

static void matrix_push(EECtx *ctx, u32 o, u32 node)
{
    RAM;
    ARG(1, o);
    ee_call_wide(ctx, method(ctx, o, 96));
    ctx->r[5].d[0] = ctx->r[2].d[0];
    ARG(1, node);
    ee_call_wide(ctx, method(ctx, node, 148));
    struct matrix_kind m = kind_of(RD(node + 96));
    u32 s = RD(o + 52);
    u32 st = state_stack(ctx, s, m.number +
                         state_first(ctx, s, RD(RD(m.class) + 8)));
    u32 n = RD(st + 8), top = n ? RD(RD(st + 16) + 4 * n - 4) : 0, by = 0, x;
    if (top)
        by = top + (m.class == G_KIND_B ? RD(RD(m.ofs) + 8) : 12);
    if (!m.ofs) {
        x = pool_next(ctx, RD(o + 72), 0x00108120u);
    } else {
        if (m.class == G_KIND_C) {
            x = pool_next(ctx, RD(o + 84), 0x00104510u);
            WRH(x + 80, 0xFFFFu);
            WRB(x + 82, 0);
        } else {
            x = pool_next(ctx, RD(o + 80), 0x00103710u);
        }
        ARG(1, x);
        ARG(2, (int16_t)m.number);
        ee_call_indirect(ctx, method(ctx, x, 92));
    }
    if (by) {
        mul_matrix(ctx, x + (m.ofs ? RD(RD(m.ofs) + 8) : 12), node + 32, by);
    } else {
        ARG(1, x);
        ARG(2, node + 32);
        ee_call_indirect(ctx, method(ctx, x, 120));
    }
    state_push(ctx, s, x);
    ref(ctx, x);
    unref(ctx, RD(node + 100));
    WR(node + 100, x);
}

/* 0020a800 */
static u32 walk_matrix(EECtx *ctx, u32 o, u32 node)
{
    RAM;
    matrix_push(ctx, o, node);
    u32 s = RD(o + 52);
    struct matrix_kind m = kind_of(RD(node + 96));
    u32 r = children(ctx, o, node);
    state_pop_number(ctx, s, m.number +
                     state_first(ctx, s, RD(RD(m.class) + 8)));
    return r == 2 ? 2 : 0;
}

/* 0020b4d0: what the node's method 156 returns is the state */
static u32 walk_value(EECtx *ctx, u32 o, u32 node)
{
    RAM;
    u32 s = RD(o + 52), x = pool_next(ctx, RD(o + 76), 0x00103ac0u);
    ARG(1, o);
    ee_call_wide(ctx, method(ctx, o, 96));
    ctx->r[5].d[0] = ctx->r[2].d[0];
    ARG(1, node);
    ee_call_wide(ctx, method(ctx, node, 156));
    uint64_t v = ctx->r[2].d[0];
    ctx->r[5].d[0] = v;
    ARG(1, o);
    ee_call_wide(ctx, method(ctx, o, 120));
    WRD(x + 16, v);
    state_push(ctx, s, x);
    u32 r = children(ctx, o, node);
    state_pop(ctx, s, x);
    ARG(1, o);
    ee_call_indirect(ctx, method(ctx, o, 124));
    return r == 2 ? 2 : 0;
}

/* 00213190: a box against the view (00212ec0's answers); the matrix for it
 * is kept with the two it is made of */
static u32 box_view(EECtx *ctx, u32 o, u32 box)
{
    RAM;
    u32 s = RD(o + 52);
    u32 a = 12 + state_top(ctx, state_stack(ctx, s,
                state_first(ctx, s, RD(RD(G_MATRIX) + 8))));
    u32 b = 12 + state_top(ctx, state_stack(ctx, s,
                state_first(ctx, s, RD(RD(G_VIEW) + 8))));
    if (RD(o + 540) != a || RD(o + 544) != b) {
        mul_matrix(ctx, o + 476, a, b);
        WR(o + 540, a);
        WR(o + 544, b);
    }
    ARG(1, o + 476);
    ARG(2, box + 8);
    ARG(3, box + 20);
    hle_00212ec0(ctx);
    return RESULT;
}

/* 00213700, 002132f0: a node visited only as far as it is in the view:
 * outside not at all, inside without tests below it */
static u32 walk_in_view(EECtx *ctx, u32 o, u32 node)
{
    RAM;
    u32 box, r, was = 0, in;
    if (!(RD(o + 228) & 0x200u) || !(box = RD(node + 12)))
        return by_table(ctx, RD(G_PLAIN), o, node);
    u32 t = RD(G_T_BOX);
    if (type_of(ctx, box) != t) {
        u32 b = RD(o + 472), gp = ctx->r[28].w[0];
        u32 lo = RD(gp - 32644u), hi = RD(gp - 32640u);
        WR(b + 8, lo);
        WR(b + 12, lo);
        WR(b + 16, lo);
        WR(b + 20, hi);
        WR(b + 24, hi);
        WR(b + 28, hi);
        ARG(1, b);
        ARG(2, box);
        f_001d97d0(ctx);
        box = b;
    }
    r = box_view(ctx, o, box);
    if (r == 3)
        return by_table(ctx, RD(G_PLAIN), o, node) == 2 ? 2 : 0;
    in = r == 1 || r == 5;
    if (!in && r != 4)
        return 0;
    state_push(ctx, RD(o + 52), RD(o + 548));
    if (in) {
        u32 plain = RD(G_PLAIN);
        was = RD(o + 28);
        ref(ctx, plain);
        unref(ctx, RD(o + 28));
        WR(o + 28, plain);
    }
    r = by_table(ctx, RD(G_PLAIN), o, node);
    if (in) {
        ref(ctx, was);
        unref(ctx, RD(o + 28));
        WR(o + 28, was);
    }
    state_pop(ctx, RD(o + 52), RD(o + 548));
    return r == 2 ? 2 : 0;
}

/* a visitor called: those above directly */
static u32 walk(EECtx *ctx, u32 fn, u32 o, u32 node)
{
    switch (fn) {
    case 0x00209de0u: return walk_states(ctx, o, node);
    case 0x0020a800u: return walk_matrix(ctx, o, node);
    case 0x0020aa80u: return walk_keyed(ctx, o, node);
    case 0x0020b4d0u: return walk_value(ctx, o, node);
    case 0x00213700u: return walk_in_view(ctx, o, node);
    case 0x0022ed40u: return children(ctx, o, node);
    }
    ARG(1, o);
    ARG(2, node);
    ee_call_indirect(ctx, fn);
    return RESULT;
}

/* ---- the states of the models to draw ---------------------------------------- */

/* 002281e0: for each model of the list (by order: their places in models),
 * and each of its parts, the states that differ from what was sent before
 * it, then its packets, after the items of [out+12] */
static void draw_list(EECtx *ctx, u32 o, u32 models, u32 order, u32 out,
                      u32 s)
{
    RAM;
    int32_t n = (int32_t)RD(models + 8);
    u32 stacks = RD(RD(s + 16) + 16), last = 0, part = 0, k;
    int parts = 0;
    for (int32_t at = 0; at < n; at++) {
        LOOP;
        u32 m = RD(RD(models + 16) + 4 * RD(RD(order + 16) + 4 * (u32)at));
        u32 l = RD(m + 28), np = RD(l + 8);
        if (!parts && np) {
            part = 0;
            parts = 1;
        }
        if (parts) {
            m = RD(RD(l + 16) + 4 * part++);
            if ((int32_t)part < (int32_t)np)
                at--;
            else
                parts = 0;
        }
        u32 states = RD(m + 12);
        if (states != last) {
            last = states;
            u32 to = RD(out + 12), nw = RD(to + 8), nold = RD(RD(o + 108) + 8);
            u32 ns = RD(states + 8);
            list_count(ctx, to, nold + nw + ns);
            u32 d = RD(RD(out + 12) + 16);
            list_count(ctx, RD(o + 104), ns);
            u32 from = RD(states + 16), nums = RD(RD(o + 104) + 16);
            for (u32 i = 0; (int32_t)i < (int32_t)ns; i++) {
                LOOP;
                u32 keyed = RD(G_T_KEYED), x = RD(from + 4 * i), num;
                if (type_of(ctx, x) == keyed) {
                    u32 f = list_find(ctx, RD(s + 36), RD(x + 16), &k);
                    turns(ctx, k);
                    num = RD(RD(RD(s + 40) + 16) + 4 * f);
                } else {
                    num = RDH(x + 10);
                }
                num += state_first(ctx, s, RDH(x + 8));
                WR(nums + 4 * i, num);
                u32 st = RD(stacks + 4 * num);
                WR(st + 48, m);
                if (RD(st + 36) != x) {
                    WR(st + 36, x);
                    WR(d + 4 * nw++, x);
                }
            }
            /* those of the one before that this one does not set: back to
             * their defaults */
            u32 old = RD(RD(o + 108) + 16);
            for (u32 i = 0; (int32_t)i < (int32_t)nold; i++) {
                LOOP;
                u32 st = RD(stacks + 4 * RD(old + 4 * i));
                if (RD(st + 48) == m)
                    continue;
                u32 def = RD(st + 20);
                if (def != RD(st + 36)) {
                    WR(st + 36, def);
                    WR(d + 4 * nw++, def);
                }
            }
            list_count(ctx, RD(out + 12), nw);
            swap_lists(ctx, o + 108, o + 104);
            WR(RD(o + 104) + 8, 0);
        }
        u32 p = RD(m + 16), np2 = RD(p + 8);
        if (np2 == 1 || np2 == 2) {
            for (u32 i = 0; i < np2; i++)
                list_push(ctx, RD(out + 12), RD(RD(p + 16) + 4 * i));
        } else {
            list_append(ctx, RD(out + 12), np2, RD(p + 16));
        }
    }
}

/* ---- the functions' entries ---------------------------------------------------- */

#define A(n) (ctx->r[3 + (n)].w[0])
#define ENTRY(ADDR, CALL) void hle_##ADDR(EECtx *ctx) { CALL; }

ENTRY(0013a8e0, list_append(ctx, A(1), A(2), A(3)))
ENTRY(00200c80, state_collect(ctx, A(1), A(2)))
ENTRY(00200e80, state_flush(ctx, A(1), A(2)))
ENTRY(00201120, keyed_push(ctx, A(1), A(2), A(3)))
ENTRY(002014d0, keyed_pop(ctx, A(1), A(2), A(3)))
ENTRY(00201a90, state_push(ctx, A(1), A(2)))
ENTRY(00201b60, state_pop(ctx, A(1), A(2)))
ENTRY(00201ef0, state_changed(ctx, A(1), A(2), A(3)))
ENTRY(00209de0, RET(walk_states(ctx, A(1), A(2))))
ENTRY(0020a800, RET(walk_matrix(ctx, A(1), A(2))))
ENTRY(0020aa80, RET(walk_keyed(ctx, A(1), A(2))))
ENTRY(0020b4d0, RET(walk_value(ctx, A(1), A(2))))
ENTRY(00213700, RET(walk_in_view(ctx, A(1), A(2))))
ENTRY(0022ea60, RET(visit(ctx, A(1), A(2))))
ENTRY(0022ed40, RET(children(ctx, A(1), A(2))))
ENTRY(002281e0, draw_list(ctx, A(1), A(2), A(3), A(4), A(5)))
