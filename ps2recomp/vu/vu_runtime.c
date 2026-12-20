/*
 * ps2recomp/vu/vu_runtime.c -- dispatcher, upload map, EFU and state I/O
 * for the recompiled VU microcode (see vu_state.h).
 */
#include <string.h>
#include "vu_state.h"
#include "vu_float.h"
#include "vu_hle.h"

void vu_reset(VUState *vu, int unit)
{
    memset(vu, 0, sizeof(*vu));
    vu->vf[0].u[3] = VU_ONE;
    vu->data_mask = unit ? 0x3fffu : 0x0fffu;
    vu->micro_mask = unit ? 0x3fffu : 0x0fffu;
    vu->budget = 0x7fffffff;
    vu->umap_gen = 1;
    vu_native_init();
}

/* the block at bi entered at off - lo: native or generated */
static inline int run_block(VUState *vu, uint32_t bi, const VUBlock *b,
                            uint32_t entry, uint32_t base)
{
    if (entry == 0 && vu_native_mode && bi < VU_MAX_BLOCKS &&
            vu_native_blk[bi])
        return vu_native_run(vu, vu_native_blk[bi] - 1, b->fn, base);
    return b->fn(vu, entry, base);
}

void vu_map_code(VUState *vu, uint32_t micro_addr, uint32_t lib_off,
                 uint32_t nbytes, const uint8_t *lib)
{
    uint32_t k;
    vu->umap_gen++;
    for (k = 0; k < nbytes; k += 8) {
        uint32_t ua = (micro_addr + k) & vu->micro_mask;
        if (lib)
            memcpy(vu->micro + ua, lib + lib_off + k, 8);
        vu->umap[ua >> 3] = (uint16_t)((lib_off + k) / 8 + 1);
    }
}

void vu_unmap_code(VUState *vu, uint32_t micro_addr, uint32_t nbytes)
{
    uint32_t k;
    vu->umap_gen++;
    for (k = 0; k < nbytes; k += 8)
        vu->umap[((micro_addr + k) & vu->micro_mask) >> 3] = 0;
}

void vu_drain(VUState *vu)
{
    /* everything in flight completes */
    while (vu->fl_n)
        vu_syncfl(vu, vu->fl_ready[vu->fl_n - 1]);
    while (vu->cl_n)
        vu_synccl(vu, vu->cl_ready[vu->cl_n - 1]);
    if (vu->q_busy)
        vu_syncq(vu, vu->q_ready);
    if (vu->p_busy)
        vu_syncp(vu, vu->p_ready);
}

#ifdef VU_PROFILE
VUProf vu_prof;

static void prof_add(uint32_t libpair, uint32_t pairs, uint64_t ns)
{
    if (libpair < VU_PROF_PAIRS) {
        vu_prof.calls[libpair]++;
        vu_prof.pairs[libpair] += pairs;
        vu_prof.ns[libpair] += ns;
    }
}
#endif

#ifdef VU_PROFILE
/* YGO_VU_CHAINS=1 in the environment: VU1's programs by the modules they go
 * through (each once, in the order first entered; ! one vu_hle_try took),
 * their number and cycles, the most cycles first at exit. The chains are
 * taken or not by the 3DS's settings (game3ds.c), so the pictures are not
 * right: PICA clips, vu_hle_build does not. */
#include <stdio.h>
#include <stdlib.h>
#define CHN 4096u
#define CHL 30u
typedef struct Chain { uint16_t n, l[CHL]; uint32_t runs; uint64_t cyc; } Chain;
static Chain chains[CHN];
static int chains_on = -1;

static int chain_cmp(const void *a, const void *b)
{
    const Chain *x = (const Chain *)a, *y = (const Chain *)b;
    return x->cyc < y->cyc ? 1 : x->cyc > y->cyc ? -1 : 0;
}

static void chains_out(void)
{
    uint64_t t = 0;
    uint32_t k, j, m;
    for (k = 0; k < CHN; k++)
        t += chains[k].cyc;
    qsort(chains, CHN, sizeof chains[0], chain_cmp);
    for (k = 0; k < 40 && chains[k].runs; k++) {
        printf("vu chain %5.1f %% %8u runs %6.0f cycles:", 100.0 * (double)chains[k].cyc / (double)t,
               (unsigned)chains[k].runs, (double)chains[k].cyc / chains[k].runs);
        for (j = 0; j < chains[k].n; j++) {
            uint32_t at = (chains[k].l[j] & 0x7fffu) * 8u;
            for (m = 0; m < vu_nmodules; m++)
                if (at >= vu_modules[m].entry && at < vu_modules[m].end)
                    break;
            printf(" %s%s", m < vu_nmodules ? vu_modules[m].name : "?",
                   chains[k].l[j] & 0x8000u ? "!" : "");
            if (m < vu_nmodules && at != vu_modules[m].entry)
                printf("+%x", (unsigned)(at - vu_modules[m].entry));
        }
        printf("\n");
    }
}

static void chain_at(Chain *c, uint32_t lib, int taken)
{
    uint16_t v = (uint16_t)(lib / 8u | (taken ? 0x8000u : 0u));
    for (uint32_t k = 0; k < c->n; k++)
        if (c->l[k] == v)
            return;
    if (c->n < CHL)
        c->l[c->n++] = v;
}

static void chain_add(const Chain *c, uint32_t cyc)
{
    uint32_t h = c->n, k;
    for (k = 0; k < c->n; k++)
        h = h * 16777619u ^ c->l[k];
    for (k = 0; k < CHN; k++) {
        Chain *d = &chains[(h + k) % CHN];
        if (d->runs && (d->n != c->n || memcmp(d->l, c->l, 2u * c->n)))
            continue;
        memcpy(d->l, c->l, sizeof c->l);
        d->n = c->n;
        d->runs++;
        d->cyc += cyc;
        return;
    }
}

static int vu_exec_(VUState *vu, uint32_t pc, Chain *c);
int vu_exec(VUState *vu, uint32_t pc)
{
    Chain c;
    uint32_t c0 = vu->cycle;
    int r;
    if (chains_on < 0) {
        chains_on = getenv("YGO_VU_CHAINS") != NULL;
        if (chains_on)
            atexit(chains_out);
    }
    if (!chains_on || vu->data_mask != 0x3fffu)
        return vu_exec_(vu, pc, NULL);
    vu_hle_mode = 1;
    vu_hle_clipcheck = vu_hle_flat = vu_hle_exact = 0;
    c.n = 0;
    r = vu_exec_(vu, pc, &c);
    chain_add(&c, vu->cycle - c0);
    return r;
}

static int vu_exec_(VUState *vu, uint32_t pc, Chain *c)
#else
int vu_exec(VUState *vu, uint32_t pc)
#endif
{
    for (;;) {
        uint32_t u, off, bi, base, k, n;
        const VUBlock *b;
        int r;
        pc &= vu->micro_mask;
        if (--vu->budget < 0) {
            vu->tpc = pc;
            return VU_STOP_BUDGET;
        }
        u = vu->umap[pc >> 3];
        if (!u || u > vu_lib_npairs || (bi = vu_pair_block[u - 1]) == 0xffffu) {
            vu->tpc = pc;
            return VU_STOP_NOCODE;
        }
        b = &vu_blocks[bi];
        off = (u - 1) * 8;
        base = pc - (off - b->lo);
        if (bi >= VU_MAX_BLOCKS || vu->blk_gen[bi] != vu->umap_gen ||
                vu->blk_base[bi] != base) {
            n = (b->hi - b->lo) / 8;
            for (k = 0; k < n; k++) {
                if (vu->umap[((base + 8 * k) & vu->micro_mask) >> 3] !=
                        (uint16_t)(b->lo / 8 + k + 1)) {
                    vu->tpc = pc;
                    return VU_STOP_SPLIT;
                }
            }
            if (bi < VU_MAX_BLOCKS) {
                vu->blk_gen[bi] = vu->umap_gen;
                vu->blk_base[bi] = base;
            }
        }
        /* a render chain taken over (vu_hle.c): on at its end */
        if (vu_hle_mode && off == b->lo && vu_hle_try(vu, off)) {
#ifdef VU_PROFILE
            if (c)
                chain_at(c, off, 1);
#endif
            pc = vu->tpc;
            continue;
        }
#ifdef VU_PROFILE
        if (c)
            chain_at(c, off, 0);
#endif
#ifdef VU_PROFILE
        if (vu_prof.clock) {
            uint32_t c0 = vu->cycle;
            uint64_t x0 = vu_prof.excl ? *vu_prof.excl : 0;
            uint64_t t0 = vu_prof.clock();
            r = run_block(vu, bi, b, off - b->lo, base);
            t0 = vu_prof.clock() - t0;
            if (vu_prof.excl)
                t0 -= *vu_prof.excl - x0;
            prof_add(u - 1, vu->cycle - c0, t0);
        } else
#endif
        r = run_block(vu, bi, b, off - b->lo, base);
        if (r != VU_RET_JUMP) {
            if (vu_hle_pending)
                vu_hle_end();
            return r;
        }
        pc = vu->tpc;
    }
}

/* ---- fast mode's fall-backs to the exact model (vu_float.h) ---------- */

uint32_t vu_xslow_add(uint32_t a, uint32_t b)
{
    unsigned f;
    return vu_fadd(a, b, &f);
}

uint32_t vu_xslow_mul(uint32_t a, uint32_t b)
{
    unsigned f;
    return vu_fmul(a, b, &f);
}

uint32_t vu_xslow_madd(uint32_t acc, uint32_t a, uint32_t b)
{
    unsigned f;
    return vu_fmadd(acc, a, b, &f);
}

/* ---- EFU: approximations built from the model's own ops (see the doc) */

static const uint32_t eexp_c[6] = {
    0x3e7fffa8u, /* 0.249998688697815 */
    0x3d0007f4u, /* 0.031257584691048 */
    0x3b29d3ffu, /* 0.002591371303424 */
    0x3933e553u, /* 0.000171562001924 */
    0x36b63510u, /* 0.000005430199963 */
    0x353961acu  /* 0.000000690600018 */
};

static uint32_t sumsq(const uint32_t *v)
{
    unsigned f;
    uint32_t s = vu_fadd(vu_fmul(v[0], v[0], &f), vu_fmul(v[1], v[1], &f), &f);
    return vu_fadd(s, vu_fmul(v[2], v[2], &f), &f);
}

uint32_t vu_efu(int op, const uint32_t *v, int fsf)
{
    unsigned f;
    uint32_t st, a = v[fsf], s;
    int k;
    switch (op) {
    case VU_EFU_ELENG:
        s = sumsq(v);
        return (s & 0x7f800000u) ? vu_fsqrt_raw(s) : 0u;
    case VU_EFU_ERLENG:
        return vu_rsqrt(VU_ONE, sumsq(v), &st);
    case VU_EFU_ESADD:
        return sumsq(v);
    case VU_EFU_ERSADD:
        return vu_div(VU_ONE, sumsq(v), &st);
    case VU_EFU_ESUM:
        return vu_fadd(vu_fadd(vu_fadd(v[0], v[1], &f), v[2], &f), v[3], &f);
    case VU_EFU_ERCPR:
        return vu_div(VU_ONE, a, &st);
    case VU_EFU_ESQRT:
        return vu_sqrt(a, &st);
    case VU_EFU_ERSQRT:
        return vu_rsqrt(VU_ONE, a, &st);
    case VU_EFU_EEXP: {
        uint32_t p = VU_ONE, xp = VU_ONE;
        for (k = 0; k < 6; k++) {
            xp = vu_fmul(xp, a, &f);
            p = vu_fadd(p, vu_fmul(eexp_c[k], xp, &f), &f);
        }
        p = vu_fmul(p, p, &f);
        p = vu_fmul(p, p, &f);
        return vu_div(VU_ONE, p, &st);
    }
    }
    return 0;
}

/* ---- state I/O, the layout of tools/vuemu.py VU.save() ---------------- */

static uint8_t *put32(uint8_t *o, uint32_t v)
{
    o[0] = (uint8_t)v; o[1] = (uint8_t)(v >> 8);
    o[2] = (uint8_t)(v >> 16); o[3] = (uint8_t)(v >> 24);
    return o + 4;
}
static const uint8_t *get32(const uint8_t *i, uint32_t *v)
{
    *v = (uint32_t)i[0] | (uint32_t)i[1] << 8 | (uint32_t)i[2] << 16 |
         (uint32_t)i[3] << 24;
    return i + 4;
}

#define STATE_WORDS (32 * 4 + 8 + 4 + 6 + 4 + 4 + 3 + 1 + 8 + 1 + 8 + 1)

size_t vu_state_size(void)
{
    return STATE_WORDS * 4 + VU_DATA_SIZE;
}

void vu_state_save(const VUState *vu, uint8_t *o)
{
    int r, k;
    for (r = 0; r < 32; r++)
        for (k = 0; k < 4; k++)
            o = put32(o, vu->vf[r].u[k]);
    for (k = 0; k < 16; k += 2)
        o = put32(o, (uint32_t)vu->vi[k] | (uint32_t)vu->vi[k + 1] << 16);
    for (k = 0; k < 4; k++)
        o = put32(o, vu->acc.u[k]);
    o = put32(o, vu->i); o = put32(o, vu->q); o = put32(o, vu->p);
    o = put32(o, vu->mac); o = put32(o, vu->status); o = put32(o, vu->clip);
    o = put32(o, vu->top); o = put32(o, vu->itop);
    o = put32(o, vu->tpc); o = put32(o, vu->cycle);
    o = put32(o, vu->q_next); o = put32(o, vu->q_ready);
    o = put32(o, vu->q_busy); o = put32(o, vu->q_flags);
    o = put32(o, vu->p_next); o = put32(o, vu->p_ready);
    o = put32(o, vu->p_busy);
    o = put32(o, vu->fl_n);
    for (k = 0; k < 4; k++) {
        o = put32(o, k < (int)vu->fl_n ? vu->fl_ready[k] : 0);
        o = put32(o, k < (int)vu->fl_n ? vu->fl_mac[k] : 0);
    }
    o = put32(o, vu->cl_n);
    for (k = 0; k < 4; k++) {
        o = put32(o, k < (int)vu->cl_n ? vu->cl_ready[k] : 0);
        o = put32(o, k < (int)vu->cl_n ? vu->cl_bits[k] : 0);
    }
    o = put32(o, (uint32_t)vu->budget);
    memcpy(o, vu->mem.b, VU_DATA_SIZE);
}

void vu_state_load(VUState *vu, const uint8_t *i)
{
    int r, k;
    uint32_t v;
    for (r = 0; r < 32; r++)
        for (k = 0; k < 4; k++)
            i = get32(i, &vu->vf[r].u[k]);
    for (k = 0; k < 16; k += 2) {
        i = get32(i, &v);
        vu->vi[k] = (uint16_t)v;
        vu->vi[k + 1] = (uint16_t)(v >> 16);
    }
    for (k = 0; k < 4; k++)
        i = get32(i, &vu->acc.u[k]);
    i = get32(i, &vu->i); i = get32(i, &vu->q); i = get32(i, &vu->p);
    i = get32(i, &vu->mac); i = get32(i, &vu->status); i = get32(i, &vu->clip);
    i = get32(i, &vu->top); i = get32(i, &vu->itop);
    i = get32(i, &vu->tpc); i = get32(i, &vu->cycle);
    i = get32(i, &vu->q_next); i = get32(i, &vu->q_ready);
    i = get32(i, &vu->q_busy); i = get32(i, &vu->q_flags);
    i = get32(i, &vu->p_next); i = get32(i, &vu->p_ready);
    i = get32(i, &vu->p_busy);
    i = get32(i, &vu->fl_n);
    for (k = 0; k < 4; k++) {
        i = get32(i, &vu->fl_ready[k]);
        i = get32(i, &vu->fl_mac[k]);
    }
    i = get32(i, &vu->cl_n);
    for (k = 0; k < 4; k++) {
        i = get32(i, &vu->cl_ready[k]);
        i = get32(i, &vu->cl_bits[k]);
    }
    i = get32(i, &v);
    vu->budget = (int32_t)v;
    memcpy(vu->mem.b, i, VU_DATA_SIZE);
}
