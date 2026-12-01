/*
 * coro_ucontext.c -- rt_platform.h coroutines on POSIX ucontext.
 */
#define _XOPEN_SOURCE 700
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <ucontext.h>
#include "rt_platform.h"

struct rt_coro {
    ucontext_t uc;
    void      *stack;
    size_t     size;
    rt_coro_fn fn;
    void      *arg;
};

static void tramp(unsigned lo, unsigned hi)
{
    rt_coro *c = (rt_coro *)(((uintptr_t)hi << 16 << 16) | (uintptr_t)lo);
    c->fn(c->arg);
    fprintf(stderr, "coroutine returned\n");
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
    getcontext(&c->uc);
    c->uc.uc_stack.ss_sp = c->stack;
    c->uc.uc_stack.ss_size = c->size;
    c->uc.uc_link = NULL;
    uintptr_t p = (uintptr_t)c;
    makecontext(&c->uc, (void (*)(void))tramp, 2, (unsigned)(p & 0xffffffffu),
                (unsigned)((p >> 16) >> 16));
}

rt_coro *rt_coro_new(size_t stack_size, rt_coro_fn fn, void *arg)
{
    rt_coro *c = (rt_coro *)calloc(1, sizeof *c);
    if (!c)
        abort();
    c->stack = malloc(stack_size);
    c->size = stack_size;
    if (!c->stack)
        abort();
    rt_coro_reset(c, fn, arg);
    return c;
}

void rt_coro_switch(rt_coro *from, rt_coro *to)
{
    swapcontext(&from->uc, &to->uc);
}
