/*
 * hle_mem.h -- what the native versions of the game's functions are written
 * with: the EE's memory, its argument and result registers, and the cycles
 * of the original's loops. Every user has a `ctx`, and a RAM; where it
 * reads or writes.
 */
#ifndef HLE_MEM_H
#define HLE_MEM_H

#include "rt.h"
#include "rt_hook.h"
#include "ee_ops.h"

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

/* the type of an object, its class's method [table+80] (hle_scene.c) */
u32 hle_type_of(EECtx *ctx, u32 o);

#endif
