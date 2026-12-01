/*
 * coro_3ds.c -- ps2rt/rt_platform.h coroutines on the 3DS.
 *
 * A hand-written ARM context switch (coro_arm.s) rather than libctru
 * threads: a switch stores r4-r11, sp, lr and d8-d15 (26 words) and loads
 * the other context's -- some 60 cycles, no kernel call. ps2rt runs exactly
 * one coroutine at a time on one core, so nothing needs a kernel thread;
 * libctru threads with handoff semaphores would cost two SVCs and a kernel
 * reschedule per switch (the game switches a few hundred times a field).
 */
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt_platform.h"

struct rt_coro {
    uint32_t   r[10];          /* r4-r11, sp, lr: the layout of coro_arm.s */
    uint64_t   d[8];           /* d8-d15 */
    void      *stack;
    size_t     size;
    rt_coro_fn fn;
    void      *arg;
};

void rt_coro_start(void);
void rt_coro_entry(rt_coro *c);

void rt_coro_entry(rt_coro *c)
{
    c->fn(c->arg);
    printf("FATAL coroutine returned\n");
    abort();
}

rt_coro *rt_coro_self(void)
{
    rt_coro *c = (rt_coro *)calloc(1, sizeof *c);
    if (!c)
        abort();
    return c;
}

void rt_coro_reset(rt_coro *c, rt_coro_fn fn, void *arg)
{
    c->fn = fn;
    c->arg = arg;
    memset(c->r, 0, sizeof c->r);
    memset(c->d, 0, sizeof c->d);
    c->r[0] = (uint32_t)(uintptr_t)c;                               /* r4 */
    c->r[8] = (uint32_t)(((uintptr_t)c->stack + c->size) & ~(uintptr_t)7);
    c->r[9] = (uint32_t)(uintptr_t)rt_coro_start;                   /* lr */
}

rt_coro *rt_coro_new(size_t stack_size, rt_coro_fn fn, void *arg)
{
    rt_coro *c = (rt_coro *)calloc(1, sizeof *c);
    if (!c)
        abort();
    c->stack = memalign(16, stack_size);
    c->size = stack_size;
    if (!c->stack) {
        printf("FATAL no memory for a %u byte coroutine stack\n",
               (unsigned)stack_size);
        fflush(stdout);
        abort();
    }
    rt_coro_reset(c, fn, arg);
    return c;
}
