/*
 * rt_platform.h -- what ps2rt needs from the platform layer.
 *
 * Coroutines: one per EE thread, plus the scheduler's own context. The PC
 * platform implements them with ucontext; the 3DS one needs a small ARM
 * context switch (callee-saved r4-r11, sp, lr, d8-d15).
 */
#ifndef PS2RT_PLATFORM_H
#define PS2RT_PLATFORM_H

#include <stddef.h>

typedef struct rt_coro rt_coro;
typedef void (*rt_coro_fn)(void *arg);

/* the context of the caller (the host main thread) */
rt_coro *rt_coro_self(void);
/* a new coroutine with its own stack; it runs fn(arg) when first switched
 * to. fn must never return. */
rt_coro *rt_coro_new(size_t stack_size, rt_coro_fn fn, void *arg);
/* restart c at fn(arg) on its stack; c must not be the running one */
void     rt_coro_reset(rt_coro *c, rt_coro_fn fn, void *arg);
/* save the running context into from and resume to */
void     rt_coro_switch(rt_coro *from, rt_coro *to);

#endif
