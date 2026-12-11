/*
 * kernel.c -- the EE kernel's syscalls (docs/ygo/ee-runtime.md section 1).
 *
 * The call number is v1; negative numbers are the interrupt-context (i*)
 * forms. Return values go to v0, sign-extended. Interrupt-context calls
 * never switch threads: they set rt.need_resched and the switch happens at
 * the poll point that delivered the interrupt.
 */
#include <string.h>
#include "rt.h"
#include "hle.h"

#define KE_OK 0
#define KE_ERROR (-1)

/* ---- thread parameters (ThreadParam / SemaParam layouts) --------------- */
/* ThreadParam: status 0, func 4, stack 8, stackSize 12, gpReg 16,
 * initPriority 20, currentPriority 24, attr 28, option 32, waitType 36,
 * waitId 40, wakeupCount 44 */

static RtThread *self_or(int tid)
{
    if (tid == 0)
        return rt.cur;
    return rt_thread_get(tid);
}

static int create_thread(uint32_t p)
{
    for (int i = 2; i < RT_MAX_THREADS; i++) {
        RtThread *t = &rt.threads[i];
        if (t->status != TS_FREE)
            continue;
        rt_coro *coro = t->coro;      /* keep a deleted thread's stack */
        memset(t, 0, sizeof *t);
        t->coro = coro;
        t->status = TS_DORMANT;
        if (rt.thread_top < i + 1)
            rt.thread_top = i + 1;
        t->entry = rt_rd32(p + 4);
        t->stack = rt_rd32(p + 8);
        t->stack_size = rt_rd32(p + 12);
        t->gp = rt_rd32(p + 16);
        t->init_prio = t->prio = (int)rt_rd32(p + 20);
        t->attr = rt_rd32(p + 28);
        t->option = rt_rd32(p + 32);
        rt_trace(RT_T_THREAD, "CreateThread %d entry %08x stack %08x+%x "
                 "prio %d\n", i, t->entry, t->stack, t->stack_size, t->prio);
        return i;
    }
    return KE_ERROR;
}

static void wake_with(RtThread *t, int result)
{
    t->wait_result = result;
    rt_make_ready(t);
}

/* ---- semaphores ---------------------------------------------------------- */

static RtSema *sema_get(int id)
{
    if (id < 0 || id >= RT_MAX_SEMAS || !rt.semas[id].used)
        return NULL;
    return &rt.semas[id];
}

static RtThread *sema_first_waiter(int id)
{
    /* the EE kernel queues waiters FIFO (attr 0) */
    RtThread *best = NULL;
    for (int i = 1; i < rt.thread_top; i++) {
        RtThread *t = &rt.threads[i];
        if ((t->status == TS_WAIT || t->status == TS_WAITSUSPEND) &&
            t->wait_type == TW_SEMA && t->wait_id == id &&
            (!best || t->seq < best->seq))
            best = t;
    }
    return best;
}

static int signal_sema(int id)
{
    RtSema *s = sema_get(id);
    if (!s)
        return KE_ERROR;
    RtThread *w = sema_first_waiter(id);
    if (w) {
        s->waiters--;
        wake_with(w, id);
    } else {
        s->count++;
    }
    return id;
}

static int wait_sema(int id)
{
    RtSema *s = sema_get(id);
    if (!s)
        return KE_ERROR;
    if (s->count > 0) {
        s->count--;
        return id;
    }
    if (rt.in_irq)
        return KE_ERROR;
    s->waiters++;
    /* seq doubles as the wait-queue order */
    rt.cur->seq = (uint64_t)(int64_t)++rt.seq;
    rt_block(TW_SEMA, id);
    return rt.cur->wait_result;
}

/* ---- handlers ------------------------------------------------------------ */

static int add_handler(RtHandler *hs, uint32_t func, int next, uint32_t arg,
                       uint32_t gp)
{
    for (int i = 0; i < 16; i++) {
        if (hs[i].used)
            continue;
        hs[i].used = 1;
        hs[i].func = func;
        hs[i].arg = arg;
        hs[i].gp = gp;
        /* next == 0: before the others, else after */
        hs[i].order = next == 0 ? -(++rt.handler_order) : ++rt.handler_order;
        return i + 1;
    }
    return KE_ERROR;
}

static int remove_handler(RtHandler *hs, int id)
{
    if (id < 1 || id > 16 || !hs[id - 1].used)
        return KE_ERROR;
    hs[id - 1].used = 0;
    return 0;
}

/* ---- alarms (the kernel patch's SetAlarm, in HSYNC units) -------------- */

static int set_alarm(uint32_t time, uint32_t func, uint32_t arg, uint32_t gp)
{
    for (int i = 0; i < 64; i++) {
        RtAlarm *a = &rt.alarms[i];
        if (a->used)
            continue;
        a->used = 1;
        a->when = rt_cycles + (uint64_t)(time & 0xffffu) * RT_HSYNC_CYCLES;
        a->func = func;
        a->arg = arg;
        a->gp = gp;
        a->hsync_time = time & 0xffffu;
        rt_soft_changed();
        rt_update_next_event();
        return i;
    }
    return KE_ERROR;
}

/* ---- the syscall dispatcher -------------------------------------------- */

static void refer_thread(RtThread *t, uint32_t p)
{
    int st = t->status;
    rt_wr32(p + 0, (uint32_t)st);
    rt_wr32(p + 4, t->entry);
    rt_wr32(p + 8, t->stack);
    rt_wr32(p + 12, t->stack_size);
    rt_wr32(p + 16, t->gp);
    rt_wr32(p + 20, (uint32_t)t->init_prio);
    rt_wr32(p + 24, (uint32_t)t->prio);
    rt_wr32(p + 28, t->attr);
    rt_wr32(p + 32, t->option);
    rt_wr32(p + 36, (uint32_t)t->wait_type);
    rt_wr32(p + 40, (uint32_t)t->wait_id);
    rt_wr32(p + 44, (uint32_t)t->wakeup_count);
}

void rt_kernel_syscall(EECtx *ctx, int32_t num)
{
    uint32_t a0 = RT_ARG(ctx, 0), a1 = RT_ARG(ctx, 1), a2 = RT_ARG(ctx, 2),
             a3 = RT_ARG(ctx, 3);
    int32_t r = 0;
    RtThread *t;

    switch (num) {
    /* ---- system ---- */
    case 2:     /* SetGsCrt(interlace, mode, ffmd) */
        rt_trace(RT_T_GS, "SetGsCrt(%u, %u, %u)\n", a0, a1, a2);
        return;
    case 4:     /* Exit */
        rt_log("Exit(%d) at %08x\n", (int)a0, ctx->pc);
        rt.quit = 1;
        rt.exit_code = (int)a0;
        rt_reschedule();
        return;
    case 7:     /* ExecPS2 */
        rt_log("ExecPS2(%08x, %08x, %d, %08x) -- not supported\n", a0, a1,
               (int)a2, a3);
        rt.quit = 1;
        rt.exit_code = 4;
        rt_reschedule();
        return;
    case 13: case 14: case 15:   /* SetV*Handler: the TLB/vector patch */
        r = 0;
        break;

    /* ---- interrupts ---- */
    case 16:    /* AddIntcHandler(cause, func, next, arg) */
        r = a0 < 15 ? add_handler(rt.intc_h[a0], a1, (int)a2, a3,
                                  ctx->r[28].w[0]) : KE_ERROR;
        rt_trace(RT_T_IRQ, "AddIntcHandler(%u, %08x) = %d\n", a0, a1, r);
        break;
    case 17:    /* RemoveIntcHandler(cause, id) */
        r = a0 < 15 ? remove_handler(rt.intc_h[a0], (int)a1) : KE_ERROR;
        break;
    case 18:    /* AddDmacHandler(ch, func, next, arg) */
        r = a0 < 16 ? add_handler(rt.dmac_h[a0], a1, (int)a2, a3,
                                  ctx->r[28].w[0]) : KE_ERROR;
        rt_trace(RT_T_IRQ, "AddDmacHandler(%u, %08x) = %d\n", a0, a1, r);
        break;
    case 19:    /* RemoveDmacHandler */
        r = a0 < 16 ? remove_handler(rt.dmac_h[a0], (int)a1) : KE_ERROR;
        break;
    case 20: case -26: {    /* _EnableIntc */
        uint32_t b = 1u << (a0 & 31);
        r = !(rt.i_mask & b);
        rt.i_mask |= b;
        rt_trace(RT_T_IRQ, "EnableIntc(%u)\n", a0);
        break;
    }
    case 21: case -27: {    /* _DisableIntc */
        uint32_t b = 1u << (a0 & 31);
        r = !!(rt.i_mask & b);
        rt.i_mask &= ~b;
        break;
    }
    case 22: case -28: {    /* _EnableDmac */
        uint32_t b = 1u << ((a0 & 15) + 16);
        r = !(rt.d_stat & b);
        rt.d_stat |= b;
        rt_trace(RT_T_IRQ, "EnableDmac(%u)\n", a0);
        break;
    }
    case 23: case -29: {    /* _DisableDmac */
        uint32_t b = 1u << ((a0 & 15) + 16);
        r = !!(rt.d_stat & b);
        rt.d_stat &= ~b;
        break;
    }
    case 252: case 254: case -252: case -254:   /* (i)SetAlarm */
        r = set_alarm(a0, a1, a2, ctx->r[28].w[0]);
        rt_trace(RT_T_IRQ, "SetAlarm(%u, %08x, %08x) = %d\n", a0, a1, a2, r);
        break;
    case 253: case 255: case -253: case -255:   /* (i)ReleaseAlarm */
        if (a0 < 64 && rt.alarms[a0].used) {
            rt.alarms[a0].used = 0;
            rt_soft_changed();
            r = 0;
        } else {
            r = KE_ERROR;
        }
        break;

    /* ---- threads ---- */
    case 32:    /* CreateThread(ThreadParam *) */
        r = create_thread(a0);
        break;
    case 33:    /* DeleteThread */
        t = rt_thread_get((int)a0);
        if (!t || t->status != TS_DORMANT) {
            r = KE_ERROR;
            break;
        }
        t->status = TS_FREE;
        r = (int32_t)a0;
        break;
    case 34:    /* StartThread(tid, arg) */
        t = rt_thread_get((int)a0);
        if (!t || t->status != TS_DORMANT) {
            r = KE_ERROR;
            break;
        }
        rt_thread_prepare(t, a1);
        rt_trace(RT_T_THREAD, "StartThread %d (%08x, %08x)\n", (int)a0,
                 t->entry, a1);
        rt_make_ready(t);
        rt_ret(ctx, (int32_t)a0);   /* the thread id (Alchemy keeps it) */
        rt_reschedule();
        return;
    case 35:    /* ExitThread */
        rt_exit_current_thread(0);
        return;
    case 36:    /* ExitDeleteThread */
        rt_exit_current_thread(1);
        return;
    case 37: case -38:  /* (i)TerminateThread */
        t = rt_thread_get((int)a0);
        if (!t || t == rt.cur) {
            r = KE_ERROR;
            break;
        }
        if (t->status == TS_WAIT && t->wait_type == TW_SEMA &&
            sema_get(t->wait_id))
            rt.semas[t->wait_id].waiters--;
        t->status = TS_DORMANT;
        t->fresh = 1;
        r = (int32_t)a0;
        break;
    case 41: case -42:  /* (i)ChangeThreadPriority(tid, prio) */
        t = self_or((int)a0);
        if (!t) {
            r = KE_ERROR;
            break;
        }
        r = t->prio;
        t->prio = (int)a1;
        rt_trace(RT_T_THREAD, "ChangeThreadPriority(%d, %d)\n",
                 rt_thread_id(t), (int)a1);
        if (t->status == TS_READY)
            t->seq = (uint64_t)(int64_t)++rt.seq;
        rt.need_resched = 1;
        if (num > 0) {
            rt_ret(ctx, r);
            rt_reschedule();
            return;
        }
        break;
    case 43: case -44: {    /* (i)RotateThreadReadyQueue(prio) */
        int prio = (int)a0;
        if (rt.cur && rt.cur->prio == prio && num > 0) {
            rt_ret(ctx, 0);
            rt.cur->status = TS_READY;
            rt.cur->seq = (uint64_t)(int64_t)++rt.seq;
            rt_yield_to_sched();
            return;
        }
        RtThread *first = NULL;
        for (int i = 1; i < rt.thread_top; i++) {
            RtThread *x = &rt.threads[i];
            if (x->status == TS_READY && x->prio == prio &&
                (!first || (int64_t)x->seq < (int64_t)first->seq))
                first = x;
        }
        if (first)
            first->seq = (uint64_t)(int64_t)++rt.seq;
        rt.need_resched = 1;
        r = 0;
        break;
    }
    case 45: case -46:  /* (i)ReleaseWaitThread */
        t = rt_thread_get((int)a0);
        if (!t || t->status != TS_WAIT) {
            r = KE_ERROR;
            break;
        }
        if (t->wait_type == TW_SEMA && sema_get(t->wait_id))
            rt.semas[t->wait_id].waiters--;
        wake_with(t, KE_ERROR);
        r = 0;
        break;
    case 47: case -47:  /* (i)GetThreadId */
        r = rt.cur ? rt_thread_id(rt.cur) : 0;
        break;
    case 48: case -49:  /* (i)ReferThreadStatus(tid, ThreadParam *) */
        t = self_or((int)a0);
        if (!t) {
            r = KE_ERROR;
            break;
        }
        if (a1)
            refer_thread(t, a1);
        r = t->status;
        break;
    case 50:    /* SleepThread */
        t = rt.cur;
        if (t->wakeup_count > 0) {
            t->wakeup_count--;
            r = rt_thread_id(t);
            break;
        }
        rt_trace(RT_T_THREAD, "SleepThread %d\n", rt_thread_id(t));
        rt_block(TW_SLEEP, 0);
        r = rt_thread_id(t);
        break;
    case 51: case -52:  /* (i)WakeupThread */
        t = rt_thread_get((int)a0);
        if (!t || t == rt.cur) {
            r = KE_ERROR;
            break;
        }
        if ((t->status == TS_WAIT || t->status == TS_WAITSUSPEND) &&
            t->wait_type == TW_SLEEP)
            wake_with(t, 0);
        else
            t->wakeup_count++;
        r = (int)a0;
        if (num > 0) {
            rt_ret(ctx, r);
            rt_reschedule();
            return;
        }
        break;
    case 53: case -54:  /* (i)CancelWakeupThread */
        t = self_or((int)a0);
        r = t ? t->wakeup_count : KE_ERROR;
        if (t)
            t->wakeup_count = 0;
        break;
    case 55: case -56:  /* (i)SuspendThread */
        t = rt_thread_get((int)a0);
        if (!t || t == rt.cur) {
            r = KE_ERROR;
            break;
        }
        if (t->status == TS_WAIT)
            t->status = TS_WAITSUSPEND;
        else if (t->status == TS_READY)
            t->status = TS_SUSPEND;
        r = (int32_t)a0;
        break;
    case 57: case -58:  /* (i)ResumeThread */
        t = rt_thread_get((int)a0);
        if (!t) {
            r = KE_ERROR;
            break;
        }
        if (t->status == TS_WAITSUSPEND)
            t->status = TS_WAIT;
        else if (t->status == TS_SUSPEND)
            rt_make_ready(t);
        r = (int32_t)a0;
        if (num > 0) {
            rt_ret(ctx, r);
            rt_reschedule();
            return;
        }
        break;

    /* ---- memory ---- */
    case 60: {  /* SetupThread(gp, stack, stack_size, args, root) */
        uint32_t size = a2, top;
        if ((int32_t)a1 == -1)
            top = EE_RAM_SIZE;
        else
            top = a1 + size;
        rt.main_stack = top - size;
        rt.main_stack_size = size;
        t = rt.cur;
        t->stack = rt.main_stack;
        t->stack_size = size;
        t->gp = a0;
        /* args: argc, argv[] -- one argument, the boot path */
        if (a3) {
            static const char path[] = "cdrom0:\\SLUS_209.40;1";
            rt_wr32(a3, 1);
            rt_wr32(a3 + 4, a3 + 0x40);
            rt_wr32(a3 + 8, 0);
            rt_wrmem(a3 + 0x40, path, sizeof path);
        }
        r = (int32_t)(top - 0x2a0u);
        rt_trace(RT_T_SYSCALL, "SetupThread(gp %08x, stack %08x+%x) sp %08x\n",
                 a0, rt.main_stack, size, (uint32_t)r);
        break;
    }
    case 61:    /* SetupHeap(start, size) */
        rt.heap_start = a0;
        rt.heap_end = (int32_t)a1 == -1 ? rt.main_stack : a0 + a1;
        r = (int32_t)rt.heap_start;
        rt_trace(RT_T_SYSCALL, "SetupHeap(%08x..%08x)\n", rt.heap_start,
                 rt.heap_end);
        break;
    case 62:    /* EndOfHeap */
        r = (int32_t)rt.heap_end;
        break;
    case 127:   /* GetMemorySize */
        r = (int32_t)EE_RAM_SIZE;
        break;

    /* ---- semaphores ---- */
    case 64: {  /* CreateSema(SemaParam *) */
        r = KE_ERROR;
        for (int i = 1; i < RT_MAX_SEMAS; i++) {
            RtSema *s = &rt.semas[i];
            if (s->used)
                continue;
            memset(s, 0, sizeof *s);
            s->used = 1;
            s->max = (int)rt_rd32(a0 + 4);
            s->init = (int)rt_rd32(a0 + 8);
            s->count = s->init;
            s->attr = rt_rd32(a0 + 16);
            s->option = rt_rd32(a0 + 20);
            r = i;
            break;
        }
        rt_trace(RT_T_THREAD, "CreateSema(init %d max %d) = %d\n",
                 (int)rt_rd32(a0 + 8), (int)rt_rd32(a0 + 4), r);
        break;
    }
    case 65: {  /* DeleteSema */
        RtSema *s = sema_get((int)a0);
        if (!s) {
            r = KE_ERROR;
            break;
        }
        RtThread *w;
        while ((w = sema_first_waiter((int)a0)) != NULL)
            wake_with(w, KE_ERROR);
        s->used = 0;
        r = (int)a0;
        if (rt.need_resched) {
            rt_ret(ctx, r);
            rt_reschedule();
            return;
        }
        break;
    }
    case 66:    /* SignalSema */
        r = signal_sema((int)a0);
        rt_ret(ctx, r);
        rt_reschedule();
        return;
    case -67:   /* iSignalSema */
        r = signal_sema((int)a0);
        break;
    case 68:    /* WaitSema */
        r = wait_sema((int)a0);
        break;
    case 69: case -70: {    /* (i)PollSema */
        RtSema *s = sema_get((int)a0);
        if (s && s->count > 0) {
            s->count--;
            r = (int)a0;
        } else {
            r = KE_ERROR;
        }
        break;
    }
    case 71: case -72: {    /* (i)ReferSemaStatus(id, SemaParam *) */
        RtSema *s = sema_get((int)a0);
        if (!s) {
            r = KE_ERROR;
            break;
        }
        rt_wr32(a1 + 0, (uint32_t)s->count);
        rt_wr32(a1 + 4, (uint32_t)s->max);
        rt_wr32(a1 + 8, (uint32_t)s->init);
        rt_wr32(a1 + 12, (uint32_t)s->waiters);
        rt_wr32(a1 + 16, s->attr);
        rt_wr32(a1 + 20, s->option);
        r = (int)a0;
        break;
    }

    /* ---- configuration ---- */
    case 74:    /* SetOsdConfigParam */
        rt.osd_config = rt_rd32(a0);
        return;
    case 75:    /* GetOsdConfigParam */
        rt_wr32(a0, rt.osd_config);
        return;

    /* ---- caches, GS ---- */
    case 97: case 98:   /* EnableCache / DisableCache */
    case 100: case -104: /* (i)FlushCache */
    case 101: case -105: /* (i)SyncDCache? */
        r = 0;
        break;
    case 112: case -112:    /* (i)GsGetIMR */
        r = (int32_t)(uint32_t)rt_gs_read(0x12001010u);
        break;
    case 113: case -113:    /* (i)GsPutIMR */
        rt_gs_priv_write(0x1010, a0);
        rt_trace(RT_T_GS, "GsPutIMR(%04x)\n", a0);
        r = 0;
        break;
    case 115:   /* SetVSyncFlag(flag *, csr *) */
        rt.vsync_flag_ptr = a0;
        rt.vsync_field_ptr = a1;
        r = 0;
        break;

    /* ---- SIF ---- */
    case 107:   /* sceSifStopDma */
        r = 0;
        break;
    case 118: case -118:    /* sceSifDmaStat: all done */
        r = -1;
        break;
    case 119: case -119:    /* sceSifSetDma(list, count) */
        rt_sif_dma(a0, (int)a1);
        r = 1;
        break;
    case 120: case -120:    /* sceSifSetDChain */
        r = 0;
        break;
    case 121: case -121:    /* sceSifSetReg(reg, value) */
        r = (int32_t)rt.sif_regs[a0 & 31];
        rt.sif_regs[a0 & 31] = a1;
        break;
    case 122: case -122:    /* sceSifGetReg */
        r = (int32_t)rt.sif_regs[a0 & 31];
        if ((a0 & 31) == 4)     /* SMFLAG: SIF init, cmd init, boot end */
            r = 0x70000;
        break;

    /* ---- debug, kernel patch, TLB ---- */
    case 124:   /* Deci2Call: no debugger */
        r = KE_ERROR;
        break;
    case 85: case 86: case 87: case 88: case 89: case 130: case 131:
        r = 0;
        break;
    case 90:    /* Copy: the kernel patch -- not run */
    case 116:   /* SetSyscall */
        r = 0;
        break;
    case 91:    /* GetEntryAddress */
        r = (int32_t)0x80076000u;
        break;
    case 128:   /* (guess) GetGsDxDyOffset */
        r = 0;
        break;

    default:
        rt_unimpl(0x5c000000u ^ (uint32_t)num,
                  "syscall %d (a0 %08x a1 %08x) at %08x\n", num, a0, a1,
                  ctx->pc);
        r = 0;
        break;
    }
    rt_ret(ctx, r);
}

void rt_kernel_init(void)
{
    /* NTSC 4:3, English (version 1 config word) */
    rt.osd_config = (1u << 4) | (1u << 13) | (1u << 16);
}

/* _InitSys's search of kernel memory for the syscall table (syscall 131
 * FindAddress, installed by the same code through SetSyscall): there is no
 * kernel to search. Leave a plausible table address where it keeps it. */
void hle_0028bb18(EECtx *ctx)
{
    rt_wr32(0x003febf8u, 0x80011f80u);
    rt_ret(ctx, 0);
}
