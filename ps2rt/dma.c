/*
 * dma.c -- the DMAC: transfers run synchronously when CHCR.STR is set; the
 * channel stays busy (STR set) for a short virtual time, then completes with
 * its D_STAT bit and, if enabled, the DMAC interrupt.
 *
 * VIF1/GIF/VIF0 data is recorded for the GS renderer; GIF packets (PATH3, and
 * PATH2 through VIF DIRECT) are walked for the registers that matter to the
 * EE side (FINISH, SIGNAL, LABEL). VU1 is a stub: MSCAL and XGKICK do nothing.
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

/* ---- GIF ------------------------------------------------------------------ */

static void gif_reg(uint32_t reg, uint64_t data)
{
    switch (reg) {
    case 0x60:  /* SIGNAL */
        rt.gs_siglblid = (rt.gs_siglblid & ~(data >> 32)) |
                         (data & (data >> 32) & 0xffffffffu);
        rt_gs_raise(1u << 0);
        break;
    case 0x61:  /* FINISH */
        rt_trace(RT_T_GS, "GIF FINISH\n");
        rt_gs_raise(1u << 1);
        break;
    case 0x62:  /* LABEL */
        rt.gs_siglblid = (rt.gs_siglblid & ~((data >> 32) << 32)) |
                         ((data & (data >> 32) & 0xffffffffu) << 32);
        break;
    }
}

/* walk GIF tags; returns the bytes used */
static void gif_walk(const uint8_t *p, uint32_t nqw)
{
    uint32_t i = 0;
    while (i < nqw) {
        uint64_t tag, regs;
        memcpy(&tag, p + i * 16, 8);
        memcpy(&regs, p + i * 16 + 8, 8);
        i++;
        uint32_t nloop = (uint32_t)(tag & 0x7fff);
        uint32_t flg = (uint32_t)(tag >> 58) & 3;
        uint32_t nreg = (uint32_t)(tag >> 60) & 15;
        if (!nreg)
            nreg = 16;
        if (flg == 0) {             /* PACKED */
            for (uint32_t l = 0; l < nloop && i < nqw; l++) {
                for (uint32_t r = 0; r < nreg && i < nqw; r++, i++) {
                    uint32_t reg = (uint32_t)(regs >> (r * 4)) & 15;
                    if (reg == 0xe) {   /* A+D */
                        uint64_t d, a;
                        memcpy(&d, p + i * 16, 8);
                        memcpy(&a, p + i * 16 + 8, 8);
                        gif_reg((uint32_t)a & 0xff, d);
                    }
                }
            }
        } else if (flg == 1) {      /* REGLIST: 64-bit words */
            uint32_t words = nloop * nreg;
            i += (words + 1) / 2;
        } else {                    /* IMAGE */
            i += nloop;
        }
    }
}

static void gif_data(int path, const uint8_t *p, uint32_t nqw)
{
    rt_rec(RT_REC_GIF, (uint32_t)path, 0, p, nqw * 16);
    gif_walk(p, nqw);
}

/* ---- VIF ----------------------------------------------------------------- */

/* VIF code stream state that survives across transfers (an UNPACK or DIRECT
 * may be split between DMA packets) */
static struct {
    uint32_t skip_words;        /* data words of the current command left */
    int      direct;            /* the remaining words are GIF data */
    uint8_t  gbuf[16];
    uint32_t glen;
} vif[2];

static uint32_t unpack_words(uint32_t cmd, uint32_t num, uint32_t cycle)
{
    uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3;
    uint32_t bits = (32u >> vl) * (vn + 1);    /* bits per vector */
    uint32_t wl = (cycle >> 8) & 0xff, cl = cycle & 0xff;
    uint32_t n = num ? num : 256;
    if (wl > cl && cl) {
        /* filling write: only cl of every wl vectors come from the stream */
        n = (n / wl) * cl + (n % wl < cl ? n % wl : cl);
    }
    return (n * bits + 31) / 32;
}

static uint32_t vif_cycle[2];

static void vif_stream(int v, const uint8_t *p, uint32_t nbytes)
{
    uint32_t nw = nbytes / 4, i = 0;
    while (i < nw) {
        if (vif[v].skip_words) {
            uint32_t k = vif[v].skip_words;
            if (k > nw - i)
                k = nw - i;
            if (vif[v].direct) {
                for (uint32_t j = 0; j < k; j++) {
                    memcpy(vif[v].gbuf + vif[v].glen, p + (i + j) * 4, 4);
                    vif[v].glen += 4;
                    if (vif[v].glen == 16) {
                        gif_walk(vif[v].gbuf, 1);
                        vif[v].glen = 0;
                    }
                }
                /* the recorder gets the DIRECT payload as GIF path 2 */
                rt_rec(RT_REC_GIF, 2, 0, p + i * 4, k * 4);
            }
            vif[v].skip_words -= k;
            i += k;
            continue;
        }
        uint32_t code;
        memcpy(&code, p + i * 4, 4);
        i++;
        uint32_t cmd = (code >> 24) & 0x7f, imm = code & 0xffff;
        uint32_t num = (code >> 16) & 0xff;
        vif[v].direct = 0;
        switch (cmd) {
        case 0x00: case 0x02: case 0x03: case 0x04: case 0x05: case 0x06:
        case 0x10: case 0x11: case 0x13: case 0x14: case 0x15: case 0x17:
            break;      /* NOP, OFFSET, BASE, ITOP, STMOD, MSKPATH3, FLUSH*,
                           MSCAL, MSCALF, MSCNT: VU1 is a stub */
        case 0x01:  /* STCYCL */
            vif_cycle[v] = imm;
            break;
        case 0x07:  /* MARK */
            rt.vif_mark[v] = imm;
            break;
        case 0x20:  /* STMASK */
            vif[v].skip_words = 1;
            break;
        case 0x30: case 0x31:   /* STROW, STCOL */
            vif[v].skip_words = 4;
            break;
        case 0x4A:  /* MPG: num instruction pairs */
            vif[v].skip_words = (num ? num : 256) * 2;
            break;
        case 0x50: case 0x51:   /* DIRECT / DIRECTHL: imm quadwords */
            vif[v].skip_words = (imm ? imm : 65536) * 4;
            vif[v].direct = 1;
            break;
        default:
            if ((cmd & 0x60) == 0x60) {         /* UNPACK */
                vif[v].skip_words = unpack_words(cmd, num, vif_cycle[v]);
            } else {
                rt_unimpl(0x7f000000u | (uint32_t)(v << 8) | cmd,
                          "VIF%d code %08x\n", v, code);
            }
        }
    }
}

/* ---- channels ------------------------------------------------------------ */

static void chan_data(int ch, const uint8_t *p, uint32_t nqw)
{
    if (!nqw)
        return;
    switch (ch) {
    case 0: case 1:
        rt_rec(RT_REC_DMA, (uint32_t)ch, 0, p, nqw * 16);
        vif_stream(ch, p, nqw * 16);
        break;
    case 2:
        rt_rec(RT_REC_DMA, 2, 0, p, nqw * 16);
        gif_data(3, p, nqw);
        break;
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

static uint32_t run_chain(int ch)
{
    uint32_t total = 0, chcr = rt.dma[ch].chcr;
    int tte = (chcr >> 6) & 1, tie = (chcr >> 7) & 1;
    int asp = (int)((chcr >> 4) & 3);
    /* a non-zero QWC at start: that data goes first (MADR) */
    if (rt.dma[ch].qwc) {
        total += run_normal(ch);
    }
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
            vif_stream(ch, tp + 8, 8);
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
    rt.dma[ch].busy = 1;
    rt.dma[ch].done_at = rt.cycles + DMA_MIN_CYCLES + n * DMA_QW_CYCLES;
    rt_update_next_event();
}

void rt_dma_fifo_write(int which, const uint8_t *qw)
{
    rt_rec(RT_REC_FIFO, (uint32_t)which, 0, qw, 16);
    if (which == 2)
        gif_walk(qw, 1);    /* single-quadword packets only */
    else
        vif_stream(which, qw, 16);
}
