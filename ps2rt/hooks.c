/*
 * hooks.c -- the ee_ctx.h hooks: memory outside main RAM, syscall/break,
 * COP0, VU control, and the address helpers the rest of ps2rt uses.
 *
 * Memory map of the slow path:
 *   0x20000000, 0x30000000, 0x80000000, 0xA0000000 + x  main RAM mirrors
 *   0x70000000..0x70003FFF                              scratchpad
 *   0x10000000..0x1000FFFF                              EE registers (hw.c)
 *   0x11000000..0x1100FFFF                              VU0/VU1 memories
 *   0x12000000..0x12001FFF                              GS privileged (hw.c)
 */
#include <string.h>
#include "rt.h"
#include "hle.h"

uint8_t *rt_ptr(uint32_t a, uint32_t len)
{
    uint32_t top = a >> 28;
    if (top == 0x0 || top == 0x2 || top == 0x3 || top == 0x8 || top == 0xA) {
        uint32_t p = a & 0x0FFFFFFFu;
        if (p < EE_RAM_SIZE && len <= EE_RAM_SIZE - p)
            return rt.ram + p;
        return NULL;
    }
    if ((a & 0xFFFFC000u) == EE_SPR_BASE &&
        (a & (EE_SPR_SIZE - 1)) + len <= EE_SPR_SIZE)
        return rt.spr + (a & (EE_SPR_SIZE - 1));
    return NULL;
}

static uint8_t *vu_ptr(uint32_t a)
{
    /* VU1's memories belong to the GS side in threaded mode */
    if (a & 0x8000u)
        rt_gsvu_vu_sync();
    switch (a & 0xF000u) {
    case 0x0000: return rt.vu0code + (a & 0xfff);
    case 0x4000: return rt.vu0mem + (a & 0xfff);
    case 0x8000: case 0x9000: case 0xA000: case 0xB000:
        return rt.vu1code + (a & 0x3fff);
    case 0xC000: case 0xD000: case 0xE000: case 0xF000:
        return rt.vu1mem + (a & 0x3fff);
    }
    return NULL;
}

uint32_t rt_rd32(uint32_t a)
{
    uint32_t v = 0;
    uint8_t *p = rt_ptr(a, 4);
    if (p)
        memcpy(&v, p, 4);
    else
        rt_unimpl(0xbad00000u ^ a, "kernel read of bad address %08x\n", a);
    return v;
}

void rt_wr32(uint32_t a, uint32_t v)
{
    uint8_t *p = rt_ptr(a, 4);
    if (p)
        memcpy(p, &v, 4);
    else
        rt_unimpl(0xbad10000u ^ a, "kernel write of bad address %08x\n", a);
}

void rt_rdmem(void *dst, uint32_t a, uint32_t len)
{
    uint8_t *p = rt_ptr(a, len);
    if (p)
        memcpy(dst, p, len);
    else
        memset(dst, 0, len);
}

void rt_wrmem(uint32_t a, const void *src, uint32_t len)
{
    uint8_t *p = rt_ptr(a, len);
    if (p)
        memcpy(p, src, len);
}

void rt_rdstr(char *buf, size_t cap, uint32_t a)
{
    size_t i = 0;
    for (; i + 1 < cap; i++) {
        uint8_t *p = rt_ptr(a + (uint32_t)i, 1);
        if (!p || !*p)
            break;
        buf[i] = (char)*p;
    }
    buf[i] = 0;
}

/* ---- memory hooks ------------------------------------------------------- */

/* RAM through its uncached mirrors (0x20000000, 0x30000000: the game
 * writes its DMA packets through the accelerated one, ~6 400 accesses a
 * vsync in Area 1, and reads some back): first, without rt_ptr or a
 * memcpy of variable size. NULL if addr is not one. */
static inline uint8_t *mirror_ptr(uint32_t addr)
{
    uint32_t p = addr & 0x0FFFFFFFu;
    return (addr >> 29) == 1 && p <= EE_RAM_SIZE - 16u ? rt.ram + p : NULL;
}

uint64_t ee_mem_read_slow(EECtx *ctx, uint32_t addr, int size)
{
    uint64_t v = 0;
    uint8_t *p = mirror_ptr(addr);
    if (p) {
        switch (size) {
        case 1: return p[0];
        case 2: { uint16_t x; memcpy(&x, p, 2); return x; }
        case 4: { uint32_t x; memcpy(&x, p, 4); return x; }
        default: memcpy(&v, p, 8); return v;
        }
    }
    p = rt_ptr(addr, (uint32_t)size);
    if (p) {
        memcpy(&v, p, (size_t)size);
        return v;
    }
    switch (addr >> 16) {
    case 0x1000:
        return rt_hw_read(ctx, addr, size);
    case 0x1100:
        memcpy(&v, vu_ptr(addr), (size_t)size);
        return v;
    case 0x1200:
        v = rt_gs_read(addr & ~7u);
        return size == 8 ? v : (v >> ((addr & 4) * 8)) &
               (size == 4 ? 0xffffffffull : 0xffffull);
    }
    rt_unimpl(0xa0000000u ^ addr, "read%d of %08x at %08x\n", size * 8, addr,
              ctx->pc);
    return 0;
}

void ee_mem_write_slow(EECtx *ctx, uint32_t addr, uint64_t v, int size)
{
    uint8_t *p = mirror_ptr(addr);
    if (p) {
        switch (size) {
        case 1: p[0] = (uint8_t)v; return;
        case 2: { uint16_t x = (uint16_t)v; memcpy(p, &x, 2); return; }
        case 4: { uint32_t x = (uint32_t)v; memcpy(p, &x, 4); return; }
        default: memcpy(p, &v, 8); return;
        }
    }
    p = rt_ptr(addr, (uint32_t)size);
    if (p) {
        memcpy(p, &v, (size_t)size);
        return;
    }
    switch (addr >> 16) {
    case 0x1000:
        rt_hw_write(ctx, addr, v, size);
        return;
    case 0x1100:
        memcpy(vu_ptr(addr), &v, (size_t)size);
        return;
    case 0x1200:
        if (size == 4 && (addr & 4)) {
            uint64_t old = rt_gs_read(addr & ~7u);
            v = (old & 0xffffffffull) | (v << 32);
        }
        rt_gs_write(addr & ~7u, v);
        return;
    }
    rt_unimpl(0xb0000000u ^ addr, "write%d of %08x = %llx at %08x\n",
              size * 8, addr, (unsigned long long)v, ctx->pc);
}

void ee_mem_read128_slow(EECtx *ctx, uint32_t addr, ee_u128 *out)
{
    uint8_t *p = mirror_ptr(addr);
    if (p) {
        memcpy(out, p, 16);
        return;
    }
    p = rt_ptr(addr, 16);
    if (p) {
        memcpy(out, p, 16);
        return;
    }
    out->d[0] = ee_mem_read_slow(ctx, addr, 8);
    out->d[1] = ee_mem_read_slow(ctx, addr + 8, 8);
}

void ee_mem_write128_slow(EECtx *ctx, uint32_t addr, const ee_u128 *v)
{
    uint8_t *p = mirror_ptr(addr);
    if (p) {
        memcpy(p, v, 16);
        return;
    }
    p = rt_ptr(addr, 16);
    if (p) {
        memcpy(p, v, 16);
        return;
    }
    if ((addr >> 16) == 0x1000 && (addr & 0xffff) >= 0x4000 &&
        (addr & 0xffff) < 0x7000) {
        rt_dma_fifo_write((int)(((addr & 0xffff) >> 12) - 4),
                          (const uint8_t *)v);
        return;
    }
    ee_mem_write_slow(ctx, addr, v->d[0], 8);
    ee_mem_write_slow(ctx, addr + 8, v->d[1], 8);
}

/* ---- syscall, break -------------------------------------------------------- */

void ee_syscall(EECtx *ctx, uint32_t pc, uint32_t code)
{
    (void)code;
    int32_t num = ctx->r[3].sw[0];
    rt_cycles += RT_SYSCALL_CYCLES;
    rt.syscalls++;
    rt.last_syscall = num;
    rt.last_syscall_pc = pc;
    if (RT_TRACING(RT_T_SYSCALL))
        rt_trace(RT_T_SYSCALL, "syscall %d (%x, %x, %x, %x) at %08x ra %08x "
                 "thread %d\n", num, ctx->r[4].w[0], ctx->r[5].w[0],
                 ctx->r[6].w[0], ctx->r[7].w[0], pc, ctx->r[31].w[0],
                 rt.cur ? rt_thread_id(rt.cur) : 0);
    rt_kernel_syscall(ctx, num);
    if (!rt.in_irq)
        rt_poll(ctx);
}

void ee_break(EECtx *ctx, uint32_t pc, uint32_t code, int kind)
{
    (void)ctx;
    rt_fatal("%s 0x%x at %08x\n", kind ? "trap" : "break", code, pc);
}

/* ---- COP0 ----------------------------------------------------------------- */

static int cur_ie(void)
{
    if (rt.in_irq)
        return 0;
    return rt.cur ? rt.cur->ie : 1;
}

uint32_t ee_cop0_read(EECtx *ctx, int reg, int sel)
{
    (void)sel;
    switch (reg) {
    case 9:     /* Count */
        return (uint32_t)rt_cycles;
    case 12:    /* Status: EIE, IE; EXL in interrupt context */
        return (cur_ie() ? 0x10000u : 0) | 1u | (rt.in_irq ? 2u : 0) |
               0x70000000u;
    case 15:    /* PRId */
        return 0x2e20;
    }
    return ctx->cop0[reg & 31];
}

void ee_cop0_write(EECtx *ctx, int reg, int sel, uint32_t v)
{
    (void)sel;
    if (reg == 12) {
        if (rt.cur && !rt.in_irq) {
            int was = rt.cur->ie;
            rt.cur->ie = (v >> 16) & 1;
            if (!was && rt.cur->ie)
                rt_poll(ctx);
        }
        return;
    }
    ctx->cop0[reg & 31] = v;
}

void ee_cop0_op(EECtx *ctx, uint32_t pc, int op)
{
    switch (op) {
    case EE_C0_EI:
        if (rt.cur && !rt.in_irq) {
            rt.cur->ie = 1;
            rt_poll(ctx);
        }
        return;
    case EE_C0_DI:
        if (rt.cur && !rt.in_irq)
            rt.cur->ie = 0;
        return;
    case EE_C0_ERET:
        rt_fatal("eret at %08x\n", pc);
        return;
    default:
        return;     /* TLB ops: no TLB */
    }
}

/* DIntr and EIntr, the library's: ~150 pairs a vsync in a 3D scene */
void hle_0028b9a0(EECtx *ctx)
{
    int was = cur_ie();
    if (was && rt.cur)
        rt.cur->ie = 0;
    ctx->r[2].d[0] = (uint64_t)was;
}

void hle_0028b9e8(EECtx *ctx)
{
    uint64_t was = (uint64_t)cur_ie();
    ctx->r[2].d[0] = was;
    if (rt.cur && !rt.in_irq) {
        ctx->pc = 0x0028b9f4u;
        rt.cur->ie = 1;
        rt_poll(ctx);
        ctx->r[2].d[0] = was;
    }
}

/* bc0f/bc0t read CPCOND0: true when the DMA channels in D_PCR are done */
int ee_cop0_cond(EECtx *ctx)
{
    (void)ctx;
    uint32_t chans = rt.d_pcr & 0x3ffu;
    for (int ch = 0; ch < 10; ch++)
        if ((chans & (1u << ch)) && rt.dma[ch].busy)
            return 0;
    return 1;
}

int ee_cop2_cond(EECtx *ctx)
{
    (void)ctx;
    return 0;
}

void ee_vu0_callms(EECtx *ctx, uint32_t addr)
{
    rt_unimpl(0xc0000000u ^ addr, "vcallms %04x at %08x\n", addr, ctx->pc);
}

uint32_t ee_vu_ctrl_read(EECtx *ctx, int reg)
{
    if (reg == EE_VI_VPU_STAT)
        return 0;       /* VU0 and VU1 idle */
    return ctx->vi[reg & 31].u;
}

void ee_vu_ctrl_write(EECtx *ctx, int reg, uint32_t v)
{
    if (reg == EE_VI_CMSAR1) {
        rt_vu1_start((v & 0xffffu) * 8u);
        return;
    }
    if (reg == EE_VI_FBRST)
        return;
    ctx->vi[reg & 31].u = v;
}

void ee_cache_op(EECtx *ctx, uint32_t op, uint32_t addr)
{
    (void)ctx; (void)op; (void)addr;
}

void ee_unresolved_call(EECtx *ctx, uint32_t addr)
{
    rt_log("UNRESOLVED call to %08x from %08x (ra %08x) -- add it with "
           "ps2recomp --entries\n", addr, ctx->pc, ctx->r[31].w[0]);
    rt_log("  v0 %08x v1 %08x a0 %08x a1 %08x s0 %08x s1 %08x t9 %08x\n",
           ctx->r[2].w[0], ctx->r[3].w[0], ctx->r[4].w[0], ctx->r[5].w[0],
           ctx->r[16].w[0], ctx->r[17].w[0], ctx->r[25].w[0]);
    rt.exit_code = 2;
    rt_fatal("stopping at an unresolved call\n");
}

void ee_bad_insn(EECtx *ctx, uint32_t pc, uint32_t word)
{
    (void)ctx;
    rt_fatal("untranslated instruction %08x at %08x\n", word, pc);
}
