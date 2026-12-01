/*
 * hw.c -- the EE hardware register model: INTC, DMAC, timers, VIF/GIF
 * status, SIO (TTY), and the GS privileged registers.
 *
 * VU1 and the GS are stubs: VIF/GIF report idle, and what would reach the
 * GS is recorded (record.c) for the GS renderer.
 */
#include <stdio.h>
#include <string.h>
#include "rt.h"

static const uint32_t dma_base[10] = {
    0x8000, 0x9000, 0xA000, 0xB000, 0xB400, 0xC000, 0xC400, 0xC800,
    0xD000, 0xD400
};

static char tty_line[256];
static size_t tty_len;

/* force the next poll point to look at interrupts */
static void kick_poll(void)
{
    rt_next_event = 0;
}

void rt_intc_raise(int cause)
{
    rt.i_stat |= 1u << cause;
    if (rt.i_mask & (1u << cause))
        kick_poll();
}

void rt_dmac_set_cis(int ch)
{
    rt.d_stat |= 1u << ch;
    if (rt.d_stat & (1u << (ch + 16)))
        kick_poll();
}

void rt_gs_raise(uint32_t bits)
{
    rt.gs_csr |= bits;
    /* IMR bits 8..12 mask SIGNAL, FINISH, HSINT, VSINT, EDWINT */
    if (bits & ~(uint32_t)(rt.gs_imr >> 8) & 0x1fu)
        rt_intc_raise(0);
}

/* ---- timers -------------------------------------------------------------- */

static uint64_t tim_div(int i)
{
    switch (rt.tim[i].mode & 3) {
    case 0: return 2;
    case 1: return 32;
    case 2: return 512;
    default: return RT_HSYNC_CYCLES;
    }
}

/* fold the ticks since base into count */
static void tim_sync(int i)
{
    uint64_t div = tim_div(i);
    if (!(rt.tim[i].mode & 0x80)) {
        rt.tim[i].base = rt_cycles;
        return;
    }
    uint64_t n = (rt_cycles - rt.tim[i].base) / div;
    rt.tim[i].base += n * div;
    uint64_t c = rt.tim[i].count + n;
    uint32_t comp = rt.tim[i].comp & 0xffff;
    if ((rt.tim[i].mode & 0x40) && comp)    /* ZRET */
        c %= comp;
    rt.tim[i].count = (uint32_t)(c & 0xffff);
}

static void tim_plan(int i)
{
    rt.tim[i].next = ~0ull;
    uint32_t mode = rt.tim[i].mode;
    if (!(mode & 0x80) || !(mode & 0x300))
        return;
    uint64_t div = tim_div(i), best = ~0ull;
    uint32_t c = rt.tim[i].count, comp = rt.tim[i].comp & 0xffff;
    if (mode & 0x100) {     /* CMPE */
        uint64_t d = comp > c ? comp - c : 0x10000u - c + comp;
        if (d == 0)
            d = 0x10000u;
        best = d;
    }
    if ((mode & 0x200) && !((mode & 0x40) && comp)) {   /* OVFE */
        uint64_t d = 0x10000u - c;
        if (d < best)
            best = d;
    }
    rt.tim[i].next = rt.tim[i].base + best * div;
}

static void tim_fire(int i)
{
    tim_sync(i);
    uint32_t comp = rt.tim[i].comp & 0xffff;
    if ((rt.tim[i].mode & 0x100) &&
        (rt.tim[i].count == comp || ((rt.tim[i].mode & 0x40) &&
                                     rt.tim[i].count == 0))) {
        rt.tim[i].mode |= 0x400;
        rt_intc_raise(9 + i);
    }
    if ((rt.tim[i].mode & 0x200) && rt.tim[i].count == 0) {
        rt.tim[i].mode |= 0x800;
        rt_intc_raise(9 + i);
    }
    /* step past the event so planning finds the next one */
    if (rt.tim[i].count == comp && !(rt.tim[i].mode & 0x40)) {
        /* nothing: the next compare is a full wrap away */
    }
    tim_plan(i);
    if (rt.tim[i].next <= rt_cycles)
        rt.tim[i].next = rt_cycles + tim_div(i);
}

uint64_t rt_hw_next_event(void)
{
    uint64_t n = ~0ull;
    for (int i = 0; i < 4; i++)
        if (rt.tim[i].next < n)
            n = rt.tim[i].next;
    for (int ch = 0; ch < 10; ch++)
        if (rt.dma[ch].busy && rt.dma[ch].done_at < n)
            n = rt.dma[ch].done_at;
    return n;
}

void rt_hw_events(void)
{
    for (int i = 0; i < 4; i++)
        if (rt.tim[i].next <= rt_cycles)
            tim_fire(i);
    for (int ch = 0; ch < 10; ch++) {
        if (!rt.dma[ch].busy || rt.dma[ch].done_at > rt_cycles)
            continue;
        rt.dma[ch].busy = 0;
        rt.dma[ch].chcr &= ~0x100u;
        rt_trace(RT_T_DMA, "DMA ch%d done\n", ch);
        rt_dmac_set_cis(ch);
    }
}

/* ---- vblank ---------------------------------------------------------------- */

void rt_hw_vblank_start(void)
{
    rt.vsync_count++;
    rt_rec_flush_frame();
    rt_rec(RT_REC_VSYNC, rt.vsync_count, 0, NULL, 0);
    rt.gs_field ^= 1;
    rt_intc_raise(2);
    rt_gs_raise(1u << 3);           /* VSINT */
    rt_pad_vblank();
    if (rt.vsync_flag_ptr) {
        rt_wr32(rt.vsync_flag_ptr, 1);
        if (rt.vsync_field_ptr) {
            uint64_t csr = rt_gs_read(0x12001000);
            rt_wr32(rt.vsync_field_ptr, (uint32_t)csr);
            rt_wr32(rt.vsync_field_ptr + 4, (uint32_t)(csr >> 32));
        }
    }
    if (RT_TRACING(RT_T_IRQ)) {
        EECtx *c = rt.poll_ctx;
        rt_trace(RT_T_IRQ, "vblank %u at cycle %llu: thread %d last pc %08x "
                 "ra %08x\n", rt.vsync_count, (unsigned long long)rt_cycles,
                 rt.cur ? rt_thread_id(rt.cur) : 0, c ? c->pc : 0,
                 c ? c->r[31].w[0] : 0);
    }
    if (rt.max_vsyncs && rt.vsync_count >= rt.max_vsyncs) {
        rt_log("reached %llu vsyncs\n", (unsigned long long)rt.max_vsyncs);
        rt.quit = 1;
    }
}

void rt_hw_vblank_end(void)
{
    rt_intc_raise(3);
}

/* ---- GS privileged registers ----------------------------------------- */

static const char *gs_name(uint32_t off)
{
    static const char *n[16] = {
        "PMODE", "SMODE1", "SMODE2", "SRFSH", "SYNCH1", "SYNCH2", "SYNCV",
        "DISPFB1", "DISPLAY1", "DISPFB2", "DISPLAY2", "EXTBUF", "EXTDATA",
        "EXTWRITE", "BGCOLOR", "?"
    };
    if (off < 0x1000)
        return n[(off >> 4) & 15];
    switch (off) {
    case 0x1000: return "CSR";
    case 0x1010: return "IMR";
    case 0x1040: return "BUSDIR";
    case 0x1080: return "SIGLBLID";
    }
    return "?";
}

uint64_t rt_gs_read(uint32_t addr)
{
    uint32_t off = addr & 0x1ff0;
    if (off < 0x1000)
        return rt.gs_priv[(off >> 4) & 15];
    switch (off) {
    case 0x1000:
        return (rt.gs_csr & 0x1f) | ((uint64_t)rt.gs_field << 13) |
               0x4000u | (0x1bu << 16) | (0x55u << 24);
    case 0x1010:
        return rt.gs_imr;
    case 0x1080:
        return rt.gs_siglblid;
    }
    rt_unimpl(0x12000000u | off, "GS read %08x\n", addr);
    return 0;
}

void rt_gs_write(uint32_t addr, uint64_t v)
{
    uint32_t off = addr & 0x1ff0;
    rt_rec(RT_REC_PRIV, 0x12000000u | off, 0, &v, 8);
    rt_trace(RT_T_GS, "GS %s = %016llx\n", gs_name(off),
             (unsigned long long)v);
    if (off < 0x1000) {
        int i = (off >> 4) & 15;
        if ((i == 7 || i == 9) && rt.gs_priv[i] != v) {
            rt.flips++;
            rt_trace(RT_T_GS, "flip %u: %s = %016llx (vsync %u)\n", rt.flips,
                     gs_name(off), (unsigned long long)v, rt.vsync_count);
        }
        rt.gs_priv[i] = v;
        return;
    }
    switch (off) {
    case 0x1000:
        if (v & 0x200)      /* RESET */
            rt.gs_csr = 0;
        rt.gs_csr &= ~(v & 0x1f);
        return;
    case 0x1010:
        rt.gs_imr = v & 0x7f00;
        return;
    case 0x1040:
        return;
    case 0x1080:
        rt.gs_siglblid = v;
        return;
    }
    rt_unimpl(0x12100000u | off, "GS write %08x = %llx\n", addr,
              (unsigned long long)v);
}

/* ---- the 0x1000xxxx block ----------------------------------------------- */

static void tty_putc(int ch)
{
    if (ch == '\n' || tty_len + 1 >= sizeof tty_line) {
        tty_line[tty_len] = 0;
        rt_log("TTY: %s\n", tty_line);
        tty_len = 0;
        if (ch == '\n')
            return;
    }
    if (ch != '\r')
        tty_line[tty_len++] = (char)ch;
}

static int dma_chan(uint32_t off)
{
    for (int i = 0; i < 10; i++)
        if ((off & 0xff00u) == dma_base[i])
            return i;
    return -1;
}

uint64_t rt_hw_read(EECtx *ctx, uint32_t addr, int size)
{
    uint32_t off = addr & 0xffffu;
    (void)ctx;
    if (off < 0x2000) {                 /* timers */
        int i = (int)(off >> 11);
        switch (off & 0x7f0) {
        case 0x00: tim_sync(i); return rt.tim[i].count;
        case 0x10: return rt.tim[i].mode;
        case 0x20: return rt.tim[i].comp;
        case 0x30: return rt.tim[i].hold;
        }
        return 0;
    }
    if (off >= 0x8000 && off < 0xE000) {
        int ch = dma_chan(off);
        if (ch >= 0) {
            switch (off & 0xf0) {
            case 0x00: return rt.dma[ch].chcr;
            case 0x10: return rt.dma[ch].madr;
            case 0x20: return rt.dma[ch].qwc;
            case 0x30: return rt.dma[ch].tadr;
            case 0x40: return rt.dma[ch].asr0;
            case 0x50: return rt.dma[ch].asr1;
            case 0x80: return rt.dma[ch].sadr;
            }
            return 0;
        }
    }
    switch (off) {
    case 0xE000: return rt.d_ctrl;
    case 0xE010: return rt.d_stat;
    case 0xE020: return rt.d_pcr;
    case 0xE030: return rt.d_sqwc;
    case 0xE040: return rt.d_rbsr;
    case 0xE050: return rt.d_rbor;
    case 0xE060: return rt.d_stadr;
    case 0xF000: return rt.i_stat;
    case 0xF010: return rt.i_mask;
    case 0xF520: return rt.d_enable;
    case 0x3000: return rt.gif_ctrl;
    case 0x3010: return rt.gif_mode;
    case 0x3020: return 0;              /* GIF_STAT: idle */
    case 0x3800: return rt.vif_stat[0];
    case 0x3C00: return rt.vif_stat[1];
    case 0x3810: return rt.vif_fbrst[0];
    case 0x3C10: return rt.vif_fbrst[1];
    case 0x3820: return rt.vif_err[0];
    case 0x3C20: return rt.vif_err[1];
    case 0x3830: return rt.vif_mark[0];
    case 0x3C30: return rt.vif_mark[1];
    case 0xF130: return 0;              /* SIO_ISR */
    case 0xF200: case 0xF210: case 0xF220: case 0xF230: case 0xF240:
        return rt.sif_regs[8 + ((off - 0xF200) >> 4)];
    }
    rt_unimpl(addr, "hw read%d %08x at %08x\n", size * 8, addr, ctx->pc);
    return rt.hw_misc[off >> 2];
}

void rt_hw_write(EECtx *ctx, uint32_t addr, uint64_t v64, int size)
{
    uint32_t off = addr & 0xffffu, v = (uint32_t)v64;
    if (RT_TRACING(RT_T_HW))
        rt_trace(RT_T_HW, "hw write%d %08x = %llx at %08x\n", size * 8, addr,
                 (unsigned long long)v64, ctx->pc);
    if (off < 0x2000) {
        int i = (int)(off >> 11);
        tim_sync(i);
        switch (off & 0x7f0) {
        case 0x00: rt.tim[i].count = v & 0xffff; break;
        case 0x10:
            /* EQUF/OVFF are cleared by writing 1 */
            rt.tim[i].mode = (v & 0x3ff) |
                             (rt.tim[i].mode & 0xc00 & ~(v & 0xc00));
            rt.tim[i].base = rt_cycles;
            break;
        case 0x20: rt.tim[i].comp = v & 0xffff; break;
        case 0x30: rt.tim[i].hold = v & 0xffff; break;
        }
        tim_plan(i);
        rt_update_next_event();
        return;
    }
    if (off >= 0x4000 && off < 0x7000) {    /* FIFOs, 64-bit halves */
        static uint8_t half[3][16];
        int w = (int)((off >> 12) - 4);
        memcpy(&half[w][off & 8], &v64, 8);
        if (off & 8)
            rt_dma_fifo_write(w, half[w]);
        return;
    }
    if (off >= 0x8000 && off < 0xE000) {
        int ch = dma_chan(off);
        if (ch >= 0) {
            switch (off & 0xf0) {
            case 0x00:
                rt.dma[ch].chcr = v;
                if (v & 0x100)
                    rt_dma_kick(ch);
                return;
            case 0x10: rt.dma[ch].madr = v; return;
            case 0x20: rt.dma[ch].qwc = v & 0xffff; return;
            case 0x30: rt.dma[ch].tadr = v; return;
            case 0x40: rt.dma[ch].asr0 = v; return;
            case 0x50: rt.dma[ch].asr1 = v; return;
            case 0x80: rt.dma[ch].sadr = v; return;
            }
            return;
        }
    }
    switch (off) {
    case 0xE000: rt.d_ctrl = v; return;
    case 0xE010:
        rt.d_stat &= ~(v & 0xe3ffu);        /* CIS, SIS/MEIS/BEIS: clear */
        rt.d_stat ^= v & 0x63ff0000u;       /* CIM, SIM, MEIM: toggle */
        if (rt.d_stat & (rt.d_stat >> 16) & 0x3ffu)
            kick_poll();
        return;
    case 0xE020: rt.d_pcr = v; return;
    case 0xE030: rt.d_sqwc = v; return;
    case 0xE040: rt.d_rbsr = v; return;
    case 0xE050: rt.d_rbor = v; return;
    case 0xE060: rt.d_stadr = v; return;
    case 0xF000:
        rt.i_stat &= ~v;
        return;
    case 0xF010:
        rt.i_mask ^= v & 0x7fff;
        if (rt.i_stat & rt.i_mask)
            kick_poll();
        return;
    case 0xF590: rt.d_enable = v; return;
    case 0x3000: rt.gif_ctrl = v & ~1u; return;     /* RST self-clears */
    case 0x3010: rt.gif_mode = v; return;
    case 0x3810: case 0x3C10:
        rt.vif_fbrst[(off >> 10) & 1] = 0;
        return;
    case 0x3820: rt.vif_err[0] = v; return;
    case 0x3C20: rt.vif_err[1] = v; return;
    case 0x3830: rt.vif_mark[0] = v; return;
    case 0x3C30: rt.vif_mark[1] = v; return;
    case 0xF180: tty_putc((int)(v & 0xff)); return;
    case 0xF200: case 0xF210: case 0xF220: case 0xF230: case 0xF240:
        rt.sif_regs[8 + ((off - 0xF200) >> 4)] = v;
        return;
    }
    rt_unimpl(addr | 0x80000000u, "hw write%d %08x = %llx at %08x\n",
              size * 8, addr, (unsigned long long)v64, ctx->pc);
    rt.hw_misc[off >> 2] = v;
}

void rt_hw_init(void)
{
    rt.gs_imr = 0x7f00;
    rt.d_ctrl = 0;
    for (int i = 0; i < 4; i++) {
        rt.tim[i].next = ~0ull;
        rt.tim[i].base = 0;
    }
    rt.next_vblank_s = RT_VSYNC_CYCLES;
    rt.next_vblank_e = ~0ull;
}
