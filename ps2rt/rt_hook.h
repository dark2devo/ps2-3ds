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

#define RT_LOOP_CYCLES 32u
#define EE_LOOP_HOOK(ctx) \
    do { if ((rt_cycles += RT_LOOP_CYCLES) >= rt_next_event) \
             rt_loop_event(ctx); } while (0)

#endif
