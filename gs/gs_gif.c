/* gs_gif.c -- GIFtag processing (PACKED, REGLIST, IMAGE), the general
 * register file, the privileged registers and the signal model. */
#include <stdlib.h>
#include <string.h>

#include "gs_internal.h"

GSState gs;

void gs_init(void)
{
    static int tables;
    free(gs.rd_buf);
    memset(&gs, 0, sizeof gs);
    memset(&gs_mem, 0, sizeof gs_mem);
    gs_lazy_reset();
    if (!tables) { gs_tables_init(); tables = 1; }
    {
        /* new VRAM and CLUT: no cache entry from before may match */
        static u64 inits;
        gs.clut_gen = ++inits << 32;
        gs_gen++;
        gs_pages_touch_all();
        gs_gen++;
    }
    gs.trx.dir = 3;
    gs.csr = (u64)0x1b << 16 | (u64)0x55 << 24;    /* REV, ID */
    gs.imr = 0x7f00;                                /* all masked */
    gs.packed_q = 1.0f;
    gs.rgbaq = (u64)0x3f800000 << 32;               /* Q = 1.0 */
}

const gs_stats *gs_get_stats(void) { return &gs.stats; }

void gs_set_irq_callback(gs_irq_fn fn, void *user)
{
    gs.irq = fn;
    gs.irq_user = user;
}

void gs_set_deinterlace(int weave) { gs.weave = weave; }

uint64_t gs_cat_ticks[GS_CAT_N];
uint64_t gs_cat_switches;
uint64_t (*gs_prof_clock)(void);
static int cat_cur;
static uint64_t cat_t;
void gs_set_prof_clock(uint64_t (*clock)(void))
{
    cat_cur = GS_CAT_OTHER;
    cat_t = clock ? clock() : 0;
    gs_prof_clock = clock;
}
uint64_t gs_cat_long_ticks;
uint32_t gs_cat_long_n[GS_CAT_N];
uint64_t gs_cat_long_max[GS_CAT_N];
const char *gs_cat_long_where[GS_CAT_N];
const char *gs_cat_where;
int gs_cat_now(void) { return cat_cur; }
/* OTHER's ticks at time t, its current stretch included */
uint64_t gs_cat_other_at(uint64_t t)
{
    return gs_cat_ticks[GS_CAT_OTHER] + (cat_cur == GS_CAT_OTHER ? t - cat_t : 0);
}
int gs_cat_switch(int k)
{
    int prev = cat_cur;
    if (k == prev)
        return prev;              /* no clock read: the same part goes on */
    uint64_t t = gs_prof_clock();
    uint64_t d = t - cat_t;
    gs_cat_ticks[prev] += d;
    if (gs_cat_long_ticks && d >= gs_cat_long_ticks) {
        gs_cat_long_n[prev]++;
        if (d > gs_cat_long_max[prev]) {
            gs_cat_long_max[prev] = d;
            gs_cat_long_where[prev] = gs_cat_where;
        }
    }
    cat_t = t;
    cat_cur = k;
    gs_cat_switches++;
    return prev;
}

/* raise CSR event bits, call the handler for the unmasked ones */
void gs_raise(u32 bits)
{
    u32 fire = 0;
    gs.csr |= bits;
    /* IMR: SIGMSK bit 8, FINISHMSK 9, HSMSK 10, VSMSK 11, EDWMSK 12 */
    if ((bits & GS_CSR_SIGNAL) && !(gs.imr & (1u << 8))) fire |= GS_CSR_SIGNAL;
    if ((bits & GS_CSR_FINISH) && !(gs.imr & (1u << 9))) fire |= GS_CSR_FINISH;
    if ((bits & GS_CSR_HSINT) && !(gs.imr & (1u << 10))) fire |= GS_CSR_HSINT;
    if ((bits & GS_CSR_VSINT) && !(gs.imr & (1u << 11))) fire |= GS_CSR_VSINT;
    if (fire && gs.irq) gs.irq(gs.irq_user, fire);
}

void gs_vsync(void)
{
    gs.csr ^= GS_CSR_FIELD;
    gs_raise(GS_CSR_VSINT);
}

/* ---- privileged ---- */

void gs_write_priv(uint32_t reg, uint64_t v)
{
    switch (reg & 0x1ff0) {
    case GS_PMODE: gs.pmode = v; break;
    case GS_SMODE1: gs.smode1 = v; break;
    case GS_SMODE2: gs.smode2 = v; break;
    case GS_SRFSH: gs.srfsh = v; break;
    case GS_SYNCH1: gs.synch1 = v; break;
    case GS_SYNCH2: gs.synch2 = v; break;
    case GS_SYNCV: gs.syncv = v; break;
    case GS_DISPFB1: gs.dispfb[0] = v; break;
    case GS_DISPLAY1: gs.display[0] = v; break;
    case GS_DISPFB2: gs.dispfb[1] = v; break;
    case GS_DISPLAY2: gs.display[1] = v; break;
    case GS_EXTBUF: gs.extbuf = v; break;
    case GS_EXTDATA: gs.extdata = v; break;
    case GS_EXTWRITE: gs.extwrite = v; break;
    case GS_BGCOLOR: gs.bgcolor = v; break;
    case GS_CSR:
        /* writing 1 clears SIGNAL/FINISH/HSINT/VSINT/EDWINT */
        gs.csr &= ~(v & 0x1f);
        if (v & GS_CSR_RESET) {
            int i;
            for (i = 0; i < 4; i++) memset(&gs.path[i], 0, sizeof gs.path[i]);
            gs.csr &= ~(u64)0x1f;
            gs.trx.dir = 3;
            gs.nv = 0;
        }
        break;
    case GS_IMR: gs.imr = v & 0x7f00; break;
    case GS_BUSDIR: gs.busdir = v; break;
    case GS_SIGLBLID: gs.siglblid = v; break;
    default: break;
    }
}

uint64_t gs_read_priv(uint32_t reg)
{
    switch (reg & 0x1ff0) {
    case GS_PMODE: return gs.pmode;
    case GS_SMODE1: return gs.smode1;
    case GS_SMODE2: return gs.smode2;
    case GS_DISPFB1: return gs.dispfb[0];
    case GS_DISPLAY1: return gs.display[0];
    case GS_DISPFB2: return gs.dispfb[1];
    case GS_DISPLAY2: return gs.display[1];
    case GS_BGCOLOR: return gs.bgcolor;
    case GS_CSR: return gs.csr;
    case GS_IMR: return gs.imr;
    case GS_BUSDIR: return gs.busdir;
    case GS_SIGLBLID: return gs.siglblid;
    default: return 0;
    }
}

/* ---- general registers ---- */

static float f32(u32 bits) { float f; memcpy(&f, &bits, 4); return f; }

static void vertex(u64 xy, u32 z, int fog, int has_fog, int kick)
{
    GSVertex *v = gs_vq_new();
    v->x = (s32)(xy & 0xffff);
    v->y = (s32)((xy >> 16) & 0xffff);
    v->z = z;
    if (has_fog) gs.fog = (u64)(fog & 0xff) << 56;
    v->f = (u8)(gs.fog >> 56);
    v->r = (u8)gs.rgbaq; v->g = (u8)(gs.rgbaq >> 8);
    v->b = (u8)(gs.rgbaq >> 16); v->a = (u8)(gs.rgbaq >> 24);
    v->q = f32((u32)(gs.rgbaq >> 32));
    v->s = f32((u32)gs.st);
    v->t = f32((u32)(gs.st >> 32));
    v->u = GS_BITS(gs.uv, 0, 14);
    v->v = GS_BITS(gs.uv, 16, 14);
    v->id = ++gs.vid;
    gs_vertex_kick(kick);
}

/* PRIM: only its attribute bits under PRMODECONT 1 are state (a GIFtag's
 * PRE writes it for every strip); as gs_write_reg(GS_PRIM, v) */
static inline void write_prim(u64 v)
{
    if ((gs.prmodecont & 1) && ((v ^ gs.prim) & 0x7f8))
        gs.regs_gen++;
    gs.prim = v & 0x7ff;
    gs.nv = 0;
}

/* a register that is state: a change counts (regs_gen), the value it has
 * already does not. The game sends most objects' registers whole, and each
 * counted write costs the GPU back end a state build with its texture
 * lookup. */
static inline void set_reg(u64 *r, u64 v)
{
    if (*r != v) {
        *r = v;
        gs.regs_gen++;
    }
}

/* (the same TEX0 may load a palette that was sent anew) */
static void write_tex0(int c, u64 v)
{
    u64 g = gs.clut_gen;
    set_reg(&gs.ctx[c].tex0, v);
    gs_clut_load(v);
    if (gs.clut_gen != g)
        gs.regs_gen++;
}

void gs_write_reg(int addr, uint64_t v)
{
    switch (addr) {
    case GS_PRIM: write_prim(v); break;
    case GS_RGBAQ: gs.rgbaq = v; break;
    case GS_ST: gs.st = v; break;
    case GS_UV: gs.uv = v; break;
    case GS_XYZF2: vertex(v, GS_BITS(v, 32, 24), (int)(v >> 56), 1, 1); break;
    case GS_XYZ2: vertex(v, (u32)(v >> 32), 0, 0, 1); break;
    case GS_XYZF3: vertex(v, GS_BITS(v, 32, 24), (int)(v >> 56), 1, 0); break;
    case GS_XYZ3: vertex(v, (u32)(v >> 32), 0, 0, 0); break;
    case GS_TEX0_1: case GS_TEX0_2: write_tex0(addr - GS_TEX0_1, v); break;
    case GS_CLAMP_1: case GS_CLAMP_2: set_reg(&gs.ctx[addr - GS_CLAMP_1].clamp, v); break;
    case GS_FOG: gs.fog = v; break;
    case GS_TEX1_1: case GS_TEX1_2: set_reg(&gs.ctx[addr - GS_TEX1_1].tex1, v); break;
    case GS_TEX2_1: case GS_TEX2_2: {
        /* PSM and the CLUT fields only (bits 20-25, 37-63) */
        const u64 m = (0x3full << 20) | (~0ull << 37);
        int k = addr - GS_TEX2_1;
        write_tex0(k, (gs.ctx[k].tex0 & ~m) | (v & m));
        break;
    }
    case GS_XYOFFSET_1: case GS_XYOFFSET_2: set_reg(&gs.ctx[addr - GS_XYOFFSET_1].xyoffset, v); break;
    case GS_PRMODECONT: set_reg(&gs.prmodecont, v); break;
    case GS_PRMODE: set_reg(&gs.prmode, v); break;
    case GS_TEXCLUT: set_reg(&gs.texclut, v); break;
    case GS_SCANMSK: set_reg(&gs.scanmsk, v); break;
    case GS_MIPTBP1_1: case GS_MIPTBP1_2: set_reg(&gs.ctx[addr - GS_MIPTBP1_1].miptbp1, v); break;
    case GS_MIPTBP2_1: case GS_MIPTBP2_2: set_reg(&gs.ctx[addr - GS_MIPTBP2_1].miptbp2, v); break;
    case GS_TEXA: set_reg(&gs.texa, v); break;
    case GS_FOGCOL: set_reg(&gs.fogcol, v); break;
    case GS_TEXFLUSH: gs.regs_gen++; break;
    case GS_SCISSOR_1: case GS_SCISSOR_2: set_reg(&gs.ctx[addr - GS_SCISSOR_1].scissor, v); break;
    case GS_ALPHA_1: case GS_ALPHA_2: set_reg(&gs.ctx[addr - GS_ALPHA_1].alpha, v); break;
    case GS_DIMX: set_reg(&gs.dimx, v); break;
    case GS_DTHE: set_reg(&gs.dthe, v); break;
    case GS_COLCLAMP: set_reg(&gs.colclamp, v); break;
    case GS_TEST_1: case GS_TEST_2: set_reg(&gs.ctx[addr - GS_TEST_1].test, v); break;
    case GS_PABE: set_reg(&gs.pabe, v); break;
    case GS_FBA_1: case GS_FBA_2: set_reg(&gs.ctx[addr - GS_FBA_1].fba, v); break;
    case GS_FRAME_1: case GS_FRAME_2: set_reg(&gs.ctx[addr - GS_FRAME_1].frame, v); break;
    case GS_ZBUF_1: case GS_ZBUF_2: set_reg(&gs.ctx[addr - GS_ZBUF_1].zbuf, v); break;
    case GS_BITBLTBUF: gs.bitbltbuf = v; break;
    case GS_TRXPOS: gs.trxpos = v; break;
    case GS_TRXREG: gs.trxreg = v; break;
    case GS_TRXDIR: gs.trxdir = v; gs.regs_gen++; gs_trx_start(); break;
    case GS_HWREG: {
        u8 b[8];
        memcpy(b, &v, 8);
        gs_trx_write(b, 8);
        break;
    }
    case GS_SIGNAL: {
        u32 id = (u32)v, msk = (u32)(v >> 32);
        u32 cur = (u32)gs.siglblid;
        gs.siglblid = (gs.siglblid & ~0xffffffffull) | ((cur & ~msk) | (id & msk));
        gs_raise(GS_CSR_SIGNAL);
        break;
    }
    case GS_FINISH: gs_raise(GS_CSR_FINISH); break;
    case GS_LABEL: {
        u32 id = (u32)v, msk = (u32)(v >> 32);
        u32 cur = (u32)(gs.siglblid >> 32);
        gs.siglblid = (gs.siglblid & 0xffffffffull) | (u64)((cur & ~msk) | (id & msk)) << 32;
        break;
    }
    default: break;
    }
}

/* ---- GIF ---- */

static void packed(int reg, const gs_u128 *q)
{
    u64 lo = q->lo, hi = q->hi;
    switch (reg) {
    case 0x0: gs_write_reg(GS_PRIM, lo & 0x7ff); break;
    case 0x1: {
        u64 r = lo & 0xff, g = (lo >> 32) & 0xff, b = hi & 0xff, a = (hi >> 32) & 0xff;
        u32 qb;
        memcpy(&qb, &gs.packed_q, 4);
        gs.rgbaq = r | g << 8 | b << 16 | a << 24 | (u64)qb << 32;
        break;
    }
    case 0x2:
        gs.st = lo;
        memcpy(&gs.packed_q, &hi, 4);
        break;
    case 0x3: gs.uv = (lo & 0x3fff) | ((lo >> 32) & 0x3fff) << 16; break;
    case 0x4: {
        u64 xy = (lo & 0xffff) | ((lo >> 32) & 0xffff) << 16;
        u32 z = (u32)(hi >> 4) & 0xffffff;
        int f = (int)(hi >> 36) & 0xff;
        int adc = (int)(hi >> 47) & 1;
        vertex(xy, z, f, 1, !adc);
        break;
    }
    case 0x5: {
        u64 xy = (lo & 0xffff) | ((lo >> 32) & 0xffff) << 16;
        int adc = (int)(hi >> 47) & 1;
        vertex(xy, (u32)hi, 0, 0, !adc);
        break;
    }
    case 0xa: gs.fog = ((hi >> 36) & 0xff) << 56; break;
    case 0xe: gs_write_reg((int)(hi & 0xff), lo); break;
    case 0xf: break;
    case 0xb: break;
    default: gs_write_reg(reg, lo); break;   /* 6..9, c, d: the register */
    }
}

static void start_tag(GSPath *p, const gs_u128 *q)
{
    int i, nreg;
    u64 lo = q->lo;
    u32 hl = (u32)q->hi;
    p->nloop = (u32)(lo & 0x7fff);
    p->eop = (int)(lo >> 15) & 1;
    p->pre = (int)(lo >> 46) & 1;
    p->prim = (lo >> 47) & 0x7ff;
    p->flg = (int)(lo >> 58) & 3;
    nreg = (int)(lo >> 60) & 15;
    p->nreg = nreg ? nreg : 16;
    /* only the registers the loop reads (p->reg < nreg); the low word
     * holds the first eight */
    for (i = 0; i < p->nreg && i < 8; i++) p->regs[i] = (u8)((hl >> (4 * i)) & 15);
    if (p->nreg > 8) {
        u32 hh = (u32)(q->hi >> 32);
        for (; i < p->nreg; i++) p->regs[i] = (u8)((hh >> (4 * (i - 8))) & 15);
    }
    p->reg = 0;
    /* ST, RGBAQ, XYZF2/XYZ2: the batched path of gs_hw.c can take it */
    p->stq = p->flg == 0 && p->nreg == 3 && (hl & 0xff) == 0x12 &&
             (p->regs[2] == 4 || p->regs[2] == 5) ? p->regs[2] : 0;
    if (p->pre && p->flg != 2) write_prim(p->prim);
    p->active = p->nloop > 0;
}

int gs_gif_idle(int path)
{
    return !gs.path[path & 3].active;
}

/* up to n qwords; with stop, only to the end of a GIFtag with EOP.
 * Returns the qwords taken. With a profiling clock the batched strips
 * count as VERTEX, and so do the GIFtags between two of them (one clock
 * read at each end of a run of strips, not two a strip: on the 3DS a
 * clock read is a system call). */
static size_t gif_run(GSPath *p, const gs_u128 *qw, size_t n, int stop)
{
    size_t i = 0;
    int pc = -1;                       /* the part before VERTEX, while in it */
    while (i < n) {
        if (!p->active) {
            start_tag(p, &qw[i++]);
            if (stop && !p->active && p->eop)
                break;
            continue;
        }
        switch (p->flg) {
        case 0: /* PACKED: one register per qword */
            if (p->stq && p->reg == 0 && gs_hw_fast && n - i >= 3) {
                u32 k = (u32)((n - i) / 3);
                if (k > p->nloop) k = p->nloop;
                if (pc < 0) pc = gs_cat_enter(GS_CAT_VERTEX);
                int done = gs_hw_packed_stq(&qw[i], k, p->stq);
                if (done) {
                    i += 3 * (size_t)k;
                    p->nloop -= k;
                    break;
                }
            }
            if (pc >= 0) { gs_cat_leave(pc); pc = -1; }
            packed(p->regs[p->reg], &qw[i++]);
            if (++p->reg == p->nreg) { p->reg = 0; p->nloop--; }
            break;
        case 1: { /* REGLIST: two registers per qword */
            int h;
            const gs_u128 *q = &qw[i++];
            if (pc >= 0) { gs_cat_leave(pc); pc = -1; }
            for (h = 0; h < 2 && p->nloop; h++) {
                u64 d = h ? q->hi : q->lo;
                int r = p->regs[p->reg];
                if (r != 0xe && r != 0xf) gs_write_reg(r, d);
                if (++p->reg == p->nreg) { p->reg = 0; p->nloop--; }
            }
            break;
        }
        default: { /* IMAGE (and the disabled FLG 3): HWREG data */
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
            /* the qwords are the bytes in order: the whole run at once */
            size_t k = n - i;
            if (k > p->nloop) k = p->nloop;
            if (pc >= 0) { gs_cat_leave(pc); pc = -1; }
            int pu = gs_cat_enter(GS_CAT_UPLOAD);
            gs_trx_write((const u8 *)&qw[i], 16 * k);
            gs_cat_leave(pu);
            i += k;
            p->nloop -= (u32)k;
            break;
#else
            u8 b[16];
            if (pc >= 0) { gs_cat_leave(pc); pc = -1; }
            memcpy(b, &qw[i].lo, 8);
            memcpy(b + 8, &qw[i].hi, 8);
            i++;
            gs_trx_write(b, 16);
            p->nloop--;
            break;
#endif
        }
        }
        if (p->nloop == 0) {
            p->active = 0;
            if (stop && p->eop)
                break;
        }
    }
    if (pc >= 0)
        gs_cat_leave(pc);
    return i;
}

void gs_gif_transfer(int path, const gs_u128 *qw, size_t n)
{
    int pc = gs_cat_enter(GS_CAT_GIF);
    gs.stats.qwords += n;
    gif_run(&gs.path[path & 3], qw, n, 0);
    gs_cat_leave(pc);
}

size_t gs_gif_kick(int path, const gs_u128 *mem, size_t mem_qwords, size_t start)
{
    GSPath *p = &gs.path[path & 3];
    size_t i = 0, pos;
    int pc;
    if (!mem_qwords) return 0;
    pc = gs_cat_enter(GS_CAT_GIF);
    pos = start % mem_qwords;
    /* in runs up to the end of the ring; stops after the packet's last
     * GIFtag (EOP) is done */
    while (i < mem_qwords) {
        size_t run = mem_qwords - pos, k;
        if (run > mem_qwords - i) run = mem_qwords - i;
        k = gif_run(p, &mem[pos], run, 1);
        i += k;
        pos += k;
        if (pos == mem_qwords) pos = 0;
        if (k < run || (!p->active && p->eop)) break;
    }
    gs.stats.qwords += i;
    gs_cat_leave(pc);
    return i;
}
