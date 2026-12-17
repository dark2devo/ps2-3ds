/*
 * rt_hook.h -- force-included into ps2recomp's generated C
 * (gcc -include ps2rt/rt_hook.h): the loop back-edge hook. It advances the
 * virtual clock and reaches the runtime's poll point when an event is due
 * (vblank, timer, DMA end, a pending interrupt...).
 */
#ifndef PS2RT_HOOK_H
#define PS2RT_HOOK_H
#include <stdint.h>
#include "ee_ctx.h"

extern uint64_t rt_cycles, rt_next_event;
void rt_loop_event(EECtx *ctx);

/* EE_PROBE=0 (the 3DS's builds; make PROBE=1 for them back) leaves out the
 * test at each function's entry and the pc stored at each call through a
 * pointer: ~7 instructions a call. Then --probe logs nothing and the stall
 * lines (boot.c) have no function entries. */
#ifndef EE_PROBE
#define EE_PROBE 1
#endif
#if EE_PROBE
extern int rt_probe;
void rt_func_entry(EECtx *ctx, uint32_t addr);
#define EE_FUNC_ENTRY(ctx, addr) \
    do { if (rt_probe) rt_func_entry(ctx, addr); } while (0)
#else
#define EE_CALL_PC(ctx, addr) ((void)0)
#endif

#define RT_LOOP_CYCLES 32u
#define EE_LOOP_HOOK(ctx) \
    do { if ((rt_cycles += RT_LOOP_CYCLES) >= rt_next_event) \
             rt_loop_event(ctx); } while (0)

#endif
