/*
 * ee_runtime_ref.c -- a minimal reference implementation of the hooks in
 * ee_ctx.h: enough for ps2recomp's tests, and a starting point for the real
 * runtime (which replaces the syscall, COP0, VU and I/O parts with the HLE).
 *
 * Memory map handled by the slow path:
 *   0x20000000, 0x30000000, 0x80000000, 0xA0000000 + x   main RAM mirrors
 *   0x70000000..0x70003FFF                               scratchpad
 *   0x11004000..0x11004FFF (and 0x11000000 mirror)       VU0 data memory
 *   anything else                                       ee_ref_io_* (logged)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ee_ctx.h"

int ee_ref_verbose = 0;
uint32_t ee_ref_last_syscall = 0xFFFFFFFFu;
unsigned ee_ref_syscalls = 0;

static uint8_t *ee_ref_ptr(EECtx *ctx, uint32_t a, int size)
{
    uint32_t top = a >> 28;
    if (top == 0x2 || top == 0x3 || top == 0x8 || top == 0xA) {
        uint32_t p = a & 0x0FFFFFFFu;
        if (p + (uint32_t)size <= EE_RAM_SIZE)
            return ctx->ram + p;
    }
    if ((a & 0xFFFFC000u) == EE_SPR_BASE)
        return ctx->spr + (a & (EE_SPR_SIZE - 1));
    if ((a & 0xFFFFF000u) == 0x11004000u || (a & 0xFFFFF000u) == 0x11000000u)
        return ctx->vu0mem + (a & (EE_VU0_MEM_SIZE - 1));
    return NULL;
}

uint64_t ee_mem_read_slow(EECtx *ctx, uint32_t addr, int size)
{
    uint8_t *p = ee_ref_ptr(ctx, addr, size);
    uint64_t v = 0;
    if (p) {
        memcpy(&v, p, (size_t)size);
        return v;
    }
    if (ee_ref_verbose)
        fprintf(stderr, "io read%d  %08x\n", size * 8, addr);
    return 0;
}

void ee_mem_write_slow(EECtx *ctx, uint32_t addr, uint64_t v, int size)
{
    uint8_t *p = ee_ref_ptr(ctx, addr, size);
    if (p) {
        memcpy(p, &v, (size_t)size);
        return;
    }
    if (ee_ref_verbose)
        fprintf(stderr, "io write%d %08x = %llx\n", size * 8, addr,
                (unsigned long long)v);
}

void ee_mem_read128_slow(EECtx *ctx, uint32_t addr, ee_u128 *out)
{
    uint8_t *p = ee_ref_ptr(ctx, addr, 16);
    if (p) memcpy(out, p, 16);
    else memset(out, 0, 16);
}

void ee_mem_write128_slow(EECtx *ctx, uint32_t addr, const ee_u128 *v)
{
    uint8_t *p = ee_ref_ptr(ctx, addr, 16);
    if (p) memcpy(p, v, 16);
}

void ee_syscall(EECtx *ctx, uint32_t pc, uint32_t code)
{
    (void)code;
    ee_ref_last_syscall = ctx->r[3].w[0];
    ee_ref_syscalls++;
    if (ee_ref_verbose)
        fprintf(stderr, "syscall %d at %08x\n", (int)ctx->r[3].sw[0], pc);
}

void ee_break(EECtx *ctx, uint32_t pc, uint32_t code, int kind)
{
    (void)ctx;
    fprintf(stderr, "%s 0x%x at %08x\n", kind ? "trap" : "break", code, pc);
    abort();
}

uint32_t ee_cop0_read(EECtx *ctx, int reg, int sel)
{
    (void)sel;
    if (reg == 9)                       /* Count */
        return ctx->cop0[9] += 1000;
    return ctx->cop0[reg & 31];
}

void ee_cop0_write(EECtx *ctx, int reg, int sel, uint32_t v)
{
    (void)sel;
    ctx->cop0[reg & 31] = v;
}

void ee_cop0_op(EECtx *ctx, uint32_t pc, int op)
{
    (void)ctx;
    if (ee_ref_verbose)
        fprintf(stderr, "cop0 op %d at %08x\n", op, pc);
}

int ee_cop0_cond(EECtx *ctx) { (void)ctx; return 1; }
int ee_cop2_cond(EECtx *ctx) { (void)ctx; return 0; }

void ee_vu0_callms(EECtx *ctx, uint32_t addr)
{
    if (ee_ref_verbose)
        fprintf(stderr, "vcallms %04x at %08x\n", addr, ctx->pc);
}

uint32_t ee_vu_ctrl_read(EECtx *ctx, int reg)
{
    return ctx->vi[reg & 31].u;
}

void ee_vu_ctrl_write(EECtx *ctx, int reg, uint32_t v)
{
    ctx->vi[reg & 31].u = v;
}

void ee_cache_op(EECtx *ctx, uint32_t op, uint32_t addr)
{
    (void)ctx; (void)op; (void)addr;
}

void ee_unresolved_call(EECtx *ctx, uint32_t addr)
{
    fprintf(stderr, "unresolved call to %08x from %08x\n", addr, ctx->pc);
    abort();
}

void ee_bad_insn(EECtx *ctx, uint32_t pc, uint32_t word)
{
    (void)ctx;
    fprintf(stderr, "untranslated instruction %08x at %08x\n", word, pc);
    abort();
}
