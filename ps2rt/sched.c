/*
 * sched.c -- EE threads as coroutines, the scheduler, poll points and
 * interrupt delivery.
 *
 * The EE kernel schedules by priority (0 highest), FIFO within a priority,
 * and does not time-slice: a running thread keeps the CPU until it blocks,
 * a better thread becomes ready (through a syscall or an interrupt
 * handler), or it rotates its queue. Here a thread gives up the host CPU only
 * at those points: rt_block() inside blocking syscalls, rt_reschedule()
 * after anything that readies a thread, and rt_poll() (loop back edges,
 * syscalls, EI) where interrupts are delivered.
 */
#include <string.h>
#include "rt.h"

#if EE_PROF
/* the shadow call stacks (ee_prof.h): the scheduler's own, while no EE
 * thread runs (interrupt handlers called from the scheduler loop) */
static ee_prof_stack ee_prof_sched;
ee_prof_stack *volatile ee_prof_cur = &ee_prof_sched;
__thread volatile uint32_t ee_prof_tag;
#endif

Rt rt;
uint64_t rt_cycles, rt_next_event;

#define IRQ_STACK_TOP 0x00078000u   /* kernel RAM: the interrupt stack */
#define THREAD_HOST_STACK (512u * 1024u)
#define MAIN_HOST_STACK   (4u * 1024u * 1024u)

static int64_t front_seq;

RtThread *rt_thread_get(int tid)
{
    if (tid <= 0 || tid >= RT_MAX_THREADS)
        return NULL;
    RtThread *t = &rt.threads[tid];
    return t->status == TS_FREE ? NULL : t;
}

int rt_thread_id(RtThread *t)
{
    return (int)(t - rt.threads);
}

static void ctx_init(EECtx *c)
{
    memset(c, 0, sizeof *c);
    c->ram = rt.ram;
    c->spr = rt.spr;
    c->vu0mem = rt.vu0mem;
    c->vf[0].f[3] = 1.0f;
}

static RtThread *pick(void)
{
    RtThread *best = NULL;
    for (int i = 1; i < rt.thread_top; i++) {
        RtThread *t = &rt.threads[i];
        if (t->status != TS_READY && t->status != TS_RUN)
            continue;
        if (!best || t->prio < best->prio ||
            (t->prio == best->prio && (int64_t)t->seq < (int64_t)best->seq))
            best = t;
    }
    return best;
}

static void thread_main(void *p)
{
    RtThread *t = (RtThread *)p;
    ee_call_indirect(&t->ctx, t->entry);
    rt_trace(RT_T_THREAD, "thread %d returned from %08x\n", rt_thread_id(t),
             t->entry);
    rt_exit_current_thread(0);
}

void rt_make_ready(RtThread *t)
{
    if (t->status == TS_WAITSUSPEND) {
        t->status = TS_SUSPEND;
        return;
    }
    t->status = TS_READY;
    t->seq = (uint64_t)(int64_t)++rt.seq;
    t->wait_type = TW_NONE;
    t->wait_id = 0;
    rt.need_resched = 1;
}

void rt_yield_to_sched(void)
{
    RtThread *t = rt.cur;
    rt_coro_switch(t->coro, rt.sched_coro);
    /* resumed by the scheduler: rt.cur == t again */
}

void rt_block(int wait_type, int wait_id)
{
    RtThread *t = rt.cur;
    if (!t || rt.in_irq)
        rt_fatal("blocking wait outside a thread (type %d id %d) at %08x\n",
                 wait_type, wait_id, t ? t->ctx.pc : 0);
    t->status = TS_WAIT;
    t->wait_type = wait_type;
    t->wait_id = wait_id;
    rt_yield_to_sched();
}

void rt_reschedule(void)
{
    RtThread *t = rt.cur;
    rt.need_resched = 0;
    if (!t || rt.in_irq)
        return;
    if (rt.quit) {
        rt_yield_to_sched();
        return;
    }
    RtThread *b = pick();
    if (!b || b == t)
        return;
    if (t->status == TS_RUN) {
        if (b->prio >= t->prio)
            return;
        /* preempted: back to the head of its priority's queue */
        t->status = TS_READY;
        t->seq = (uint64_t)--front_seq;
        rt_trace(RT_T_THREAD, "preempt %d by %d\n", rt_thread_id(t),
                 rt_thread_id(b));
    }
    rt_yield_to_sched();
}

void rt_exit_current_thread(int delete_it)
{
    RtThread *t = rt.cur;
    rt_trace(RT_T_THREAD, "thread %d exits%s\n", rt_thread_id(t),
             delete_it ? " (deleted)" : "");
    t->status = delete_it ? TS_FREE : TS_DORMANT;
    t->fresh = 1;
    rt_yield_to_sched();
    rt_fatal("dead thread %d resumed\n", rt_thread_id(t));
}

void rt_thread_init_main(void)
{
    RtThread *t = &rt.threads[1];
    memset(t, 0, sizeof *t);
    if (rt.thread_top < 2)
        rt.thread_top = 2;
    ctx_init(&t->ctx);
    t->status = TS_READY;
    t->prio = t->init_prio = 0;
    t->entry = 0;               /* set by the loader (ELF entry) */
    t->ie = 1;
    t->fresh = 1;
    t->coro = rt_coro_new(MAIN_HOST_STACK, thread_main, t);
}

/* used by StartThread */
void rt_thread_prepare(RtThread *t, uint32_t arg)
{
    ctx_init(&t->ctx);
    t->ctx.r[4].d[0] = arg;
    t->ctx.r[28].d[0] = (uint64_t)(int64_t)(int32_t)t->gp;
    t->ctx.r[29].d[0] = (uint64_t)(int64_t)(int32_t)
                        (t->stack + t->stack_size - 0x2a0u);
    t->ctx.r[30].d[0] = t->ctx.r[29].d[0];
    t->arg = arg;
    t->ie = 1;
    t->fresh = 1;
    t->wakeup_count = 0;
    t->prio = t->init_prio;
    if (!t->coro)
        t->coro = rt_coro_new(THREAD_HOST_STACK, thread_main, t);
}

void rt_sched_init(void)
{
    rt.sched_coro = rt_coro_self();
    ctx_init(&rt.irq_ctx);
}

/* ---- events and interrupts --------------------------------------------- */

void rt_update_next_event(void)
{
    uint64_t n = rt.next_vblank_s;
    if (rt.next_vblank_e < n)
        n = rt.next_vblank_e;
    uint64_t h = rt_hw_next_event();
    if (h < n)
        n = h;
    if (rt.soft_next < n)
        n = rt.soft_next;
    rt_next_event = n;
}

void rt_events(void)
{
    if (rt_cycles >= rt.next_vblank_s) {
        rt.next_vblank_e = rt.next_vblank_s +
                           (uint64_t)RT_VBLANK_LINES * RT_HSYNC_CYCLES;
        rt.next_vblank_s += RT_VSYNC_CYCLES;
        rt_hw_vblank_start();
    }
    if (rt_cycles >= rt.next_vblank_e) {
        rt.next_vblank_e = ~0ull;
        rt_hw_vblank_end();
    }
    rt_hw_events();
    rt_update_next_event();
}

/* the earliest alarm or callback due, kept in rt.soft_next: soft_due()
 * runs at every poll (each EI, syscall and loop hook's event), and went
 * over the 64 alarms each time */
void rt_soft_changed(void)
{
    uint64_t n = ~0ull;
    for (int i = 0; i < 64; i++)
        if (rt.alarms[i].used && rt.alarms[i].when < n)
            n = rt.alarms[i].when;
    for (int i = 0; i < rt.ncbs; i++)
        if (rt.cbs[i].when < n)
            n = rt.cbs[i].when;
    rt.soft_next = n;
}

static int soft_due(void)
{
    return rt.soft_next <= rt_cycles;
}

int rt_irq_pending(void)
{
    if (rt.i_stat & rt.i_mask)
        return 1;
    if (rt.d_stat & (rt.d_stat >> 16) & 0x3ffu)
        return 1;
    return soft_due();
}

void rt_call_guest(uint32_t func, uint32_t gp, uint32_t a0, uint32_t a1,
                   uint32_t a2, uint32_t *ret)
{
    EECtx *c = &rt.irq_ctx;
    int was = rt.in_irq;
    rt.in_irq = 1;
    for (int i = 1; i < 32; i++)
        c->r[i].d[0] = c->r[i].d[1] = 0;
    c->r[4].d[0] = (uint64_t)(int64_t)(int32_t)a0;
    c->r[5].d[0] = (uint64_t)(int64_t)(int32_t)a1;
    c->r[6].d[0] = (uint64_t)(int64_t)(int32_t)a2;
    c->r[28].d[0] = (uint64_t)(int64_t)(int32_t)gp;
    c->r[29].d[0] = IRQ_STACK_TOP - 0x100u;
    c->pc = func;
    rt_trace(RT_T_IRQ, "  call %08x(%x, %x, %x)\n", func, a0, a1, a2);
    ee_call_indirect(c, func);
    if (ret)
        *ret = c->r[2].w[0];
    rt.in_irq = was;
}

static void run_handlers(RtHandler *hs, int cause)
{
    /* in registration order (`order`), lowest first */
    int done[16] = {0};
    for (;;) {
        int bi = -1;
        for (int i = 0; i < 16; i++) {
            if (hs[i].used && !done[i] &&
                (bi < 0 || hs[i].order < hs[bi].order))
                bi = i;
        }
        if (bi < 0)
            return;
        done[bi] = 1;
        uint32_t r = 0;
        rt_call_guest(hs[bi].func, hs[bi].gp, (uint32_t)cause, hs[bi].arg, 0,
                      &r);
        if ((int32_t)r < 0)
            return;
    }
}

void rt_deliver_irqs(void)
{
    if (rt.in_irq)
        return;
    for (int round = 0; round < 16; round++) {
        int any = 0;
        uint32_t pend = rt.i_stat & rt.i_mask;
        for (int c = 0; c < 15; c++) {
            if (!(pend & (1u << c)))
                continue;
            any = 1;
            rt.i_stat &= ~(1u << c);
            rt_trace(RT_T_IRQ, "INTC %d at cycle %llu\n", c,
                     (unsigned long long)rt_cycles);
            run_handlers(rt.intc_h[c], c);
        }
        uint32_t dp = rt.d_stat & (rt.d_stat >> 16) & 0x3ffu;
        for (int ch = 0; ch < 10; ch++) {
            if (!(dp & (1u << ch)))
                continue;
            any = 1;
            rt.d_stat &= ~(1u << ch);
            rt_trace(RT_T_IRQ, "DMAC %d at cycle %llu\n", ch,
                     (unsigned long long)rt_cycles);
            run_handlers(rt.dmac_h[ch], ch);
        }
        for (int i = 0; i < 64; i++) {
            RtAlarm *a = &rt.alarms[i];
            if (!a->used || a->when > rt_cycles)
                continue;
            any = 1;
            a->used = 0;
            rt_soft_changed();
            rt_trace(RT_T_IRQ, "alarm %d -> %08x\n", i, a->func);
            rt_call_guest(a->func, a->gp, (uint32_t)i, a->hsync_time, a->arg,
                          NULL);
        }
        for (int i = 0; i < rt.ncbs;) {
            if (rt.cbs[i].when > rt_cycles) {
                i++;
                continue;
            }
            if (rt.cbs[i].io && !rt_cd_ready()) {
                /* the disc thread still reads: look again later */
                rt.cbs[i].when = rt_cycles + RT_VSYNC_CYCLES / 16;
                rt_soft_changed();
                i++;
                continue;
            }
            RtCallback cb = rt.cbs[i];
            memmove(&rt.cbs[i], &rt.cbs[i + 1],
                    (size_t)(rt.ncbs - i - 1) * sizeof cb);
            rt.ncbs--;
            rt_soft_changed();
            any = 1;
            rt_trace(RT_T_IRQ, "callback %08x(%08x)\n", cb.func, cb.arg);
            rt_call_guest(cb.func, cb.gp, cb.arg, 0, 0, NULL);
        }
        if (!any)
            break;
    }
    rt_update_next_event();
}

void rt_poll(EECtx *ctx)
{
    if (rt.in_irq)
        return;
    rt.poll_ctx = ctx;
    if (rt_cycles >= rt_next_event)
        rt_events();
    if ((!rt.cur || rt.cur->ie) && rt_irq_pending())
        rt_deliver_irqs();
    if (rt.need_resched || rt.quit)
        rt_reschedule();
}

/* EE_LOOP_HOOK's slow path */
void rt_loop_event(EECtx *ctx)
{
    rt_poll(ctx);
}

/* a heuristic guest backtrace: words on the stack that are return addresses
 * (the instruction two before is a jal or jalr) */
static void backtrace(const EECtx *c, uint32_t top)
{
    uint32_t sp = c->r[29].w[0] & 0x01fffff0u;
    if (!top || top > EE_RAM_SIZE || sp >= top)
        return;
    rt_log("    stack:");
    int n = 0;
    for (uint32_t a = sp; a < top && n < 24; a += 4) {
        uint32_t v = rt_rd32(a);
        if (v < 0x00100008u || v >= 0x003d8750u || (v & 3))
            continue;
        uint32_t w = rt_rd32(v - 8);
        if ((w >> 26) == 3 || (w & 0xfc00003fu) == 9) {
            rt_log(" %08x", v);
            n++;
        }
    }
    rt_log("\n");
}

static void dump_threads(void)
{
    for (int i = 1; i < rt.thread_top; i++) {
        RtThread *t = &rt.threads[i];
        if (t->status == TS_FREE)
            continue;
        rt_log("  thread %d: status %d prio %d entry %08x wait %d/%d pc %08x"
               " ra %08x\n", i, t->status, t->prio, t->entry, t->wait_type,
               t->wait_id, t->ctx.pc, t->ctx.r[31].w[0]);
        backtrace(&t->ctx, t->stack + t->stack_size);
    }
}

void rt_sched_run(void)
{
    rt_update_next_event();
    while (!rt.quit) {
        RtThread *t = pick();
        if (!t) {
            /* idle: jump to the next event */
            rt_update_next_event();
            if (rt_next_event == ~0ull) {
                rt_log("deadlock: no thread ready and no event pending\n");
                dump_threads();
                rt.quit = 1;
                rt.exit_code = 3;
                break;
            }
            if (rt_cycles < rt_next_event)
                rt_cycles = rt_next_event;
            rt_events();
            if (rt_irq_pending())
                rt_deliver_irqs();
            continue;
        }
        if (t->fresh) {
            t->fresh = 0;
            rt_coro_reset(t->coro, thread_main, t);
#if EE_PROF
            t->prof.n = 0;
#endif
        }
        rt.cur = t;
        t->status = TS_RUN;
#if EE_PROF
        ee_prof_cur = &t->prof;
#endif
        rt_coro_switch(rt.sched_coro, t->coro);
#if EE_PROF
        ee_prof_cur = &ee_prof_sched;
#endif
        rt.cur = NULL;
    }
}

/* the running EE thread's guessed callers (the stall sampler) */
void rt_backtrace_cur(void)
{
    RtThread *t = rt.cur;
    if (t)
        backtrace(&t->ctx, t->stack + t->stack_size);
}

void rt_dump_threads(void)
{
    dump_threads();
}
