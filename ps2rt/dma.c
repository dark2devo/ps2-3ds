/*
 * dma.c -- the DMAC: transfers run synchronously when CHCR.STR is set; the
 * channel stays busy (STR set) for a short virtual time, then completes with
 * its D_STAT bit and, if enabled, the DMAC interrupt.
 *
 * VIF0/VIF1 data goes to the VIF parser and GIF data to the GS (gsvu.c).
 */
#include <string.h>
#include "rt.h"

#define DMA_MIN_CYCLES 64u
#define DMA_QW_CYCLES  8u

static uint8_t *dma_mem(uint32_t addr, uint32_t len)
{
    if (addr & 0x80000000u)     /* SPR bit */
        return (addr & 0x3fffu) + len <= EE_SPR_SIZE ?
               rt.spr + (addr & 0x3fffu) : NULL;
    addr &= 0x01fffff0u;
    return addr + len <= EE_RAM_SIZE ? rt.ram + addr : NULL;
}

/* ---- channels ------------------------------------------------------------ */

/* the EE address of a host pointer from dma_mem (for MPG: the VU library
 * is recognised by where the code comes from) */
static uint32_t ee_addr(const uint8_t *p)
{
    if (p >= rt.ram && p < rt.ram + EE_RAM_SIZE)
        return (uint32_t)(p - rt.ram);
    return 0x70000000u + (uint32_t)(p - rt.spr);
}

static void chan_data(int ch, const uint8_t *p, uint32_t nqw)
{
    if (!nqw)
        return;
    switch (ch) {
    case 0: case 1:
        rt_vif(ch, p, nqw * 16, ee_addr(p));
        break;
    case 2: {
        EE_PROF_TAG_BEGIN(EE_TAG_GSCALL);
        rt_gif(3, p, nqw);
        EE_PROF_TAG_END();
        break;
    }
    default:
        break;
    }
}

static uint32_t run_normal(int ch)
{
    uint32_t qwc = rt.dma[ch].qwc;
    uint8_t *src = dma_mem(rt.dma[ch].madr, qwc * 16);
    if (!src) {
        rt_unimpl(0xd0000000u | (uint32_t)ch, "DMA ch%d bad MADR %08x\n", ch,
                  rt.dma[ch].madr);
        return qwc;
    }
    if (ch == 9) {              /* toSPR */
        uint32_t sa = rt.dma[ch].sadr & 0x3ff0u;
        for (uint32_t i = 0; i < qwc; i++)
            memcpy(rt.spr + ((sa + i * 16) & 0x3ff0u), src + i * 16, 16);
    } else if (ch == 8) {       /* fromSPR */
        uint32_t sa = rt.dma[ch].sadr & 0x3ff0u;
        for (uint32_t i = 0; i < qwc; i++)
            memcpy(src + i * 16, rt.spr + ((sa + i * 16) & 0x3ff0u), 16);
    } else {
        chan_data(ch, src, qwc);
    }
    rt.dma[ch].madr += qwc * 16;
    rt.dma[ch].qwc = 0;
    return qwc;
}

/* run_chain below for VIF1 when the VU thread parses its data: ~900 tags a
 * vsync in a 3D scene, so the channel's registers are kept in locals.
 * Returns at a tag it does not take (a bad address), for run_chain */
static int chain_vif1(uint32_t *total)
{
    uint32_t ta = rt.dma[1].tadr, hi = rt.dma[1].chcr & 0xffffu, n = 0;
    uint32_t madr = rt.dma[1].madr, top = 0;
    uint32_t asr[2] = { rt.dma[1].asr0, rt.dma[1].asr1 };
    int tie = (hi >> 7) & 1, asp = (int)((hi >> 4) & 3), end = 0;
    EE_PROF_TAG_BEGIN(EE_TAG_VIF1);
    while (!end && n < 1u << 20) {      /* (a chain without an end) */
        if (ta >= 0x70000000u)          /* the scratchpad */
            break;
        ta &= 0x1ffffff0u;
        if (ta >= EE_RAM_SIZE)
            break;
        uint32_t w[2], qwc, data, next = 0;
        memcpy(w, rt.ram + ta, 8);
        qwc = w[0] & 0xffffu;
        data = ta + 16;
        int up = 0;
        switch (w[0] >> 28 & 7) {
        case 0: data = w[1] & ~15u; end = 1; break;             /* REFE */
        case 1: next = data + qwc * 16; break;                  /* CNT */
        case 2: next = w[1] & ~15u; break;                      /* NEXT */
        case 3: case 4: next = data; data = w[1] & ~15u; break; /* REF(S) */
        case 5: next = w[1] & ~15u; up = 1; break;              /* CALL */
        case 6:                                                 /* RET */
            if (asp) {
                up = -1;
                next = asr[asp >= 2];
            } else {
                end = 1;
            }
            break;
        case 7: end = 1; break;                                 /* END */
        }
        if (asp + up > 2) {
            end = 0;
            break;
        }
        if (qwc) {
            uint32_t a = data & 0x1fffffffu;
            if (data >= 0x70000000u || a >= EE_RAM_SIZE ||
                qwc * 16 > EE_RAM_SIZE - a) {
                end = 0;
                break;
            }
            rt_vif1_put(rt.ram + a, qwc * 16, a);
        }
        if (up > 0)
            asr[asp] = ta + 16 + qwc * 16;
        asp += up;
        n += qwc + 1;
        madr = data + qwc * 16;
        top = w[0] & 0xffff0000u;
        ta = next;
        if (w[0] >> 31 && tie)
            end = 1;
    }
    EE_PROF_TAG_END();
    if (n) {
        rt.dma[1].tadr = ta;
        rt.dma[1].madr = madr;
        rt.dma[1].asr0 = asr[0];
        rt.dma[1].asr1 = asr[1];
        rt.dma[1].chcr = (hi & ~0x30u) | (uint32_t)asp << 4 | top;
    }
    *total += n;
    return end;
}

static uint32_t run_chain(int ch)
{
    uint32_t total = 0, chcr = rt.dma[ch].chcr;
    int tte = (chcr >> 6) & 1, tie = (chcr >> 7) & 1;
    /* a non-zero QWC at start: that data goes first (MADR) */
    if (rt.dma[ch].qwc) {
        total += run_normal(ch);
    }
    if (ch == 1 && !tte && rt_vif1_own() && chain_vif1(&total))
        return total;
    int asp = (int)((rt.dma[ch].chcr >> 4) & 3);
    for (int guard = 0; guard < 1 << 20; guard++) {
        uint32_t ta = rt.dma[ch].tadr;
        uint8_t *tp = dma_mem(ta, 16);
        if (!tp) {
            rt_unimpl(0xd1000000u | (uint32_t)ch, "DMA ch%d bad TADR %08x\n",
                      ch, ta);
            break;
        }
        uint64_t tag;
        memcpy(&tag, tp, 8);
        uint32_t qwc = (uint32_t)(tag & 0xffff);
        uint32_t id = (uint32_t)(tag >> 28) & 7;
        uint32_t addr = (uint32_t)(tag >> 32) & 0xfffffff0u;
        int irq = (int)((tag >> 31) & 1);
        rt.dma[ch].chcr = (rt.dma[ch].chcr & 0xffffu) |
                          ((uint32_t)(tag >> 16) & 0xffff0000u);
        if (tte && (ch == 0 || ch == 1))
            rt_vif(ch, tp + 8, 8, ta + 8);
        uint32_t data = ta + 16, next = 0;
        int end = 0;
        switch (id) {
        case 0: data = addr; end = 1; break;                 /* REFE */
        case 1: next = ta + 16 + qwc * 16; break;            /* CNT */
        case 2: next = addr; break;                          /* NEXT */
        case 3: case 4: data = addr; next = ta + 16; break;  /* REF(S) */
        case 5:                                              /* CALL */
            next = addr;
            if (asp == 0) rt.dma[ch].asr0 = ta + 16 + qwc * 16;
            else rt.dma[ch].asr1 = ta + 16 + qwc * 16;
            asp++;
            break;
        case 6:                                              /* RET */
            if (asp > 0) {
                asp--;
                next = asp == 0 ? rt.dma[ch].asr0 : rt.dma[ch].asr1;
            } else {
                end = 1;
            }
            break;
        case 7: end = 1; break;                              /* END */
        }
        uint8_t *dp = dma_mem(data, qwc * 16);
        if (qwc && !dp) {
            rt_unimpl(0xd2000000u | (uint32_t)ch, "DMA ch%d bad data %08x\n",
                      ch, data);
        } else if (qwc) {
            if (ch == 9) {
                uint32_t sa = rt.dma[ch].sadr & 0x3ff0u;
                for (uint32_t i = 0; i < qwc; i++)
                    memcpy(rt.spr + ((sa + i * 16) & 0x3ff0u), dp + i * 16, 16);
                rt.dma[ch].sadr += qwc * 16;
            } else {
                chan_data(ch, dp, qwc);
            }
        }
        total += qwc + 1;
        rt.dma[ch].madr = data + qwc * 16;
        rt.dma[ch].tadr = next;
        if (end || (irq && tie))
            break;
    }
    rt.dma[ch].chcr = (rt.dma[ch].chcr & ~0x30u) | ((uint32_t)asp << 4);
    rt.dma[ch].qwc = 0;
    return total;
}

void rt_dma_kick(int ch)
{
    uint32_t chcr = rt.dma[ch].chcr, n;
    int mode = (int)((chcr >> 2) & 3);
    EE_PROF_TAG_BEGIN(EE_TAG_DMA);
    /* prof=1: VIF1's DMA (the chain and the VIF1 parser), less any wait
     * for room in q1; timed by kick (~6 a vsync), not by DMA tag (~900) */
    int tm = ch == 1 && rt.prof_detail;
    uint64_t t0 = tm ? rt.clock() : 0, w0 = rt.prof_wait;
    rt_trace(RT_T_DMA, "DMA ch%d kick CHCR %08x MADR %08x QWC %u TADR %08x "
             "at %08x\n", ch, chcr, rt.dma[ch].madr, rt.dma[ch].qwc,
             rt.dma[ch].tadr, rt.cur ? rt.cur->ctx.pc : 0);
    if (ch >= 3 && ch <= 7 && ch != 4) {
        rt_unimpl(0xd3000000u | (uint32_t)ch, "DMA ch%d (IPU/SIF) kicked: "
                  "CHCR %08x\n", ch, chcr);
    }
    if (mode == 1 && (ch == 0 || ch == 1 || ch == 2 || ch == 4 || ch == 6 ||
                      ch == 9))
        n = run_chain(ch);
    else
        n = run_normal(ch);
    if (tm)
        rt.prof_vif1 += rt.clock() - t0 - (rt.prof_wait - w0);
    rt.dma[ch].busy = 1;
    rt.dma[ch].done_at = rt_cycles + DMA_MIN_CYCLES + n * DMA_QW_CYCLES;
    {
        EE_PROF_TAG_BEGIN(EE_TAG_IRQCHK);
        rt_gsvu_irq_check();
        EE_PROF_TAG_END();
    }
    rt_update_next_event();
    EE_PROF_TAG_END();
}

void rt_dma_fifo_write(int which, const uint8_t *qw)
{
    if (which == 2)
        rt_gif(3, qw, 1);
    else
        rt_vif(which, qw, 16, 0);
    rt_gsvu_irq_check();
}
