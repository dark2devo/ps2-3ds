/*
 * rt.h -- internals of ps2rt, the EE HLE runtime for ps2recomp's C.
 *
 * Portable C99 (host gcc and devkitARM). Platform services (coroutines,
 * the host clock is never used) come through rt_platform.h.
 *
 * One global runtime (`rt`). Every EE thread owns an EECtx and a host
 * coroutine: the generated code's C call stack *is* the guest call stack,
 * so a thread switch is a coroutine switch. Switches happen only inside
 * blocking syscalls and at the poll points (EE_LOOP_HOOK, syscalls, some
 * register reads) where interrupts are delivered. Interrupt handlers run as
 * nested calls on the current host stack with their own EECtx (the kernel
 * interrupt stack in kernel RAM), so the interrupted thread's registers are
 * untouched.
 *
 * Time is virtual: rt.cycles counts EE cycles (294.912 MHz), advanced by the
 * loop hook, syscalls, and, when every thread waits, straight to the next
 * event. Nothing depends on the host clock: runs are deterministic.
 */
#ifndef PS2RT_RT_H
#define PS2RT_RT_H

#include <stdint.h>
#include <stddef.h>
#include "ee_ctx.h"
#include "ee_prof.h"
#include "rt_platform.h"
#include "rt_hook.h"

#define RT_EE_HZ        294912000u
#define RT_BUS_HZ       (RT_EE_HZ / 2)
/* NTSC field: 59.94 Hz -> 4 920 120 EE cycles; 262.5 lines a field */
#define RT_VSYNC_CYCLES 4920120u
#define RT_HSYNC_CYCLES 18743u      /* 4920120 / 262.5 */
#define RT_VBLANK_LINES 22u         /* VBLANK_S .. VBLANK_E */

#define RT_SYSCALL_CYCLES 200u

#define RT_IOP_RAM_SIZE 0x00200000u
#define RT_MAX_THREADS  256
#define RT_MAX_SEMAS    256

/* ---- logging ---------------------------------------------------------- */
enum {
    RT_T_SYSCALL = 1 << 0, RT_T_RPC = 1 << 1, RT_T_DMA = 1 << 2,
    RT_T_GS = 1 << 3, RT_T_IRQ = 1 << 4, RT_T_THREAD = 1 << 5,
    RT_T_HW = 1 << 6, RT_T_FILE = 1 << 7, RT_T_CALL = 1 << 8
};
void rt_log(const char *fmt, ...);
void rt_trace(unsigned cat, const char *fmt, ...);
/* once per distinct key: an unimplemented thing, logged with the caller */
void rt_unimpl(uint32_t key, const char *fmt, ...);
void rt_fatal(const char *fmt, ...);
#define RT_TRACING(cat) (rt.trace & (cat))

/* ---- threads ------------------------------------------------------------ */
enum { TS_FREE = 0, TS_RUN = 1, TS_READY = 2, TS_WAIT = 4, TS_SUSPEND = 8,
       TS_WAITSUSPEND = 12, TS_DORMANT = 16 };
enum { TW_NONE = 0, TW_SLEEP = 1, TW_SEMA = 2,
       TW_FIELD = 3 };      /* not the game's: until the next vblank (sif.c) */

typedef struct RtThread {
    int      status;
    int      prio, init_prio;
    uint32_t entry, stack, stack_size, gp, attr, option;
    uint32_t arg;
    int      wait_type, wait_id;
    int      wakeup_count;
    int      ie;            /* COP0 Status.EIE of this thread */
    int      wait_result;
    uint64_t seq;           /* ready-queue order within a priority */
    int      fresh;         /* coroutine must be (re)started at entry */
    EECtx    ctx;
    rt_coro *coro;
#if EE_PROF
    ee_prof_stack prof;     /* its guest call stack (ee_prof.h) */
#endif
} RtThread;

typedef struct RtSema {
    int      used;
    int      count, max, init;
    uint32_t attr, option;
    int      waiters;
} RtSema;

typedef struct RtHandler {
    int      used;
    uint32_t func, arg, gp;
    int      order;
} RtHandler;

typedef struct RtAlarm {
    int      used;
    uint64_t when;
    uint32_t func, arg, gp;
    uint32_t hsync_time;
} RtAlarm;

/* a deferred "interrupt context" callback (SIF RPC end functions) */
typedef struct RtCallback {
    uint64_t when;
    uint32_t func, arg, gp;
    uint32_t cd;            /* the SifRpcClientData: busy until it ran */
    int      io;            /* waits for the disc read too (rt_cd_ready) */
} RtCallback;


/* ---- the runtime ------------------------------------------------------ */
typedef struct Rt {
    uint8_t *ram, *spr, *vu0mem, *vu1mem, *vu0code, *vu1code;
    uint8_t *iop_ram;

    uint64_t max_vsyncs;
    unsigned trace;
    int      quit, exit_code;
    const char *disc_dir;
    const char *dump_dir;
    uint32_t max_frames;

    /* threads */
    RtThread threads[RT_MAX_THREADS];
    int      thread_top;    /* 1 + the highest slot ever used: the loops
                             * over threads stop there (pick() and the
                             * semaphore queues ran over all 256 slots,
                             * ~1 500 ticks each, at every reschedule) */
    RtThread *cur;          /* running thread (NULL in the scheduler) */
    rt_coro *sched_coro;
    uint64_t seq;
    int      need_resched;
    int      in_irq;
    EECtx    irq_ctx;
    RtSema   semas[RT_MAX_SEMAS];

    /* kernel */
    uint32_t heap_start, heap_end;
    uint32_t main_stack, main_stack_size;
    RtHandler intc_h[15][16];
    RtHandler dmac_h[16][16];
    int      handler_order;
    RtAlarm  alarms[64];
    RtCallback cbs[64];
    int      ncbs;
    uint64_t soft_next;     /* the earliest alarm or callback due (~0:
                             * none); rt_soft_changed() after any change */
    uint32_t vsync_flag_ptr, vsync_field_ptr;
    uint32_t osd_config;
    uint32_t sif_regs[32];

    /* hardware */
    uint32_t i_stat, i_mask;
    uint32_t d_ctrl, d_stat, d_pcr, d_sqwc, d_rbsr, d_rbor, d_stadr;
    uint32_t d_enable;
    struct { uint32_t chcr, madr, qwc, tadr, asr0, asr1, sadr;
             uint64_t done_at; int busy; } dma[10];
    struct { uint32_t count, mode, comp, hold; uint64_t base;
             uint64_t next; } tim[4];
    uint32_t vif_stat[2], vif_fbrst[2], vif_err[2], vif_mark[2];
    uint32_t gif_ctrl, gif_mode;
    uint32_t hw_misc[0x10000 / 4];  /* plain storage for 0x10000000..ffff */
    uint32_t cop0_status_base;

    /* time */
    uint64_t next_vblank_s, next_vblank_e;
    uint32_t vsync_count;
    EECtx   *poll_ctx;              /* the context of the last poll */
    uint32_t frame_steps;           /* calls of the game's frame step */
    uint32_t flips;                 /* DISPFB changes */
    uint32_t step_fields;           /* Ps2rtConfig.step_fields; may change */
    uint32_t vram_end;              /* Ps2rtConfig.vram_end */
    float    wide;                  /* Ps2rtConfig.wide */
    int      buttons3ds;            /* Ps2rtConfig.buttons3ds */
    uint32_t jump, jump_vsync;      /* ps2rt_cursor_jump: 0 none */
    uint32_t cursor_vsync;          /* the game last read the cursor's stick, | 1 */
    uint32_t battle_vsync;          /* the battle's loop last ran (002c81e0 called), | 1 */
    uint32_t scene_dlg_node;        /* a scene's dialog window (ps2rt_dialog_up) */
    uint32_t dialog_node[4];        /* message boxes' window nodes seen */
    uint32_t msg_node;              /* a battle's blue message's window */
    uint32_t sortie_node;           /* Select Monster's blue message's window */
    uint32_t scene_vsync;           /* pad.c: "attack" reached the scene */
    uint32_t step_vsync;            /* the vsync of the last frame step */
    uint32_t steps_held;            /* frame steps that waited for it */
    int      frameskip;             /* Ps2rtConfig.frameskip */
    int      vu_skip;               /* frameskip: VU1 drawing skipped now */
    uint32_t vu_skipped;            /* VU1 programs skipped so far */

    /* per-frame callback (the platform writes images) */
    void   (*on_frame)(uint32_t vsync, void *user);
    void    *on_frame_user;

    /* live pad input (Ps2rtConfig.pad_read) */
    void   (*pad_read)(uint16_t *buttons, uint8_t sticks[4], void *user);
    void    *pad_user;

    /* host time split, with Ps2rtConfig.clock (else all zero). Only with
     * prof_detail (Ps2rtConfig.prof_detail and a clock): VU programs
     * (including the GS work of their XGKICKs), all GS work (GIF paths,
     * XGKICK), and the part of the GS work done inside VU programs */
    uint64_t (*clock)(void);
    int      prof_detail;
    uint64_t prof_vu, prof_gs, prof_gs_in_vu;
    uint64_t prof_snd;              /* the SPU2 mixer (sound.c) */
    uint64_t prof_vif1;             /* VIF1 DMA kicks: the chain and the
                                     * VIF1 parser (part of EE+runtime) */
    int      prof_in_vu;

    /* threaded GS side (Ps2rtConfig.gs_thread, NULL: serial). prof_vu,
     * prof_gs and prof_gs_in_vu are then the GS thread's (VU0 programs
     * count as EE time); prof_wait is the EE thread's time blocked on it,
     * prof_gs_idle the VU thread's time waiting (for work or for room),
     * prof_ee_idle the part of prof_wait the EE thread slept (the rest it
     * ran the GS stage), gs_syncs the waits for everything queued */
#define RT_WAIT_KICK  0   /* the end of a kick that may raise SIGNAL/FINISH */
#define RT_WAIT_CSR   1   /* the EE reads CSR or SIGLBLID */
#define RT_WAIT_VUMEM 2   /* the EE touches VU1's memories */
#define RT_WAIT_FULL  3   /* everything queued, the GS stage too */
    const struct Ps2rtThreadOps *gs_thread;
    uint64_t prof_wait;
    uint64_t prof_gs_idle, prof_ee_idle;
    uint64_t prof_vu_q2;    /* of prof_gs_idle: the VU thread waiting for room in q2 */
    uint32_t gs_syncs;
    uint32_t vu_sig_late;           /* VU1 runs whose SIGNAL/FINISH the EE
                                     * foresaw wrongly (gsvu.c, ee_kick_irq) */
    /* prof_wait by where the EE waited (RT_WAIT_*; the rest of prof_wait
     * is waiting for room in the queue), and the number of waits */
    uint64_t prof_wait_site[4];
    uint32_t wait_site_n[4];
    /* the GS stage on a thread of its own (gs_stage_thread): 1, and that
     * thread's time waiting for work; prof_gs is then its GS work */
    int      gs_stage_thread;
    /* VIF1 data parsed once (gsvu.c, VcEnt): tags taken from the cache,
     * learnt, changed since, found changed by the VU thread, emptied */
    int      no_vif_thread;     /* VIF1 parsed on the EE thread */
    int      no_vif_cache;
    int      no_vif_models;     /* their programs run each time */
    uint32_t vu1_from;          /* VU1 drawing programs not run before it */
    /* hle_view.c: 1 draws the views no one sees too; views skipped */
    int      draw_hidden;
    uint32_t views_hidden;
    uint32_t vc_hits, vc_learnt, vc_changed, vc_stale, vc_flushes;
    uint32_t vt_models, vt_tmpls;   /* model batches sent without their
                                     * program; templates learnt */
    uint32_t q1_bytes, q2_bytes;    /* the queues' sizes asked for (0: default) */
    uint64_t prof_gss_idle;
    /* prof (GS stage thread): its time by q2 record type (gsvu.c R_*),
     * of that outside the GS parts (gs.h, OTHER), and the records */
    uint64_t prof_rec[16], prof_rec_other[16];
    uint32_t prof_rec_n[16];
    /* gaps between one record's end and the next one's start (the GS
     * thread asleep between them not counted), by size: under
     * prof_gap_t[0], [1], [2] and the rest (thresholds set at boot
     * from clock_hz with prof_detail; none set, none counted): their time and number; their
     * time by the record before them; and of it, the time from a
     * record's end to q2_run's return (its wake-up signals) */
    uint64_t prof_gapb[4], prof_gap_t[3], prof_gap_after[16], prof_gap_sig;
    uint32_t prof_gapb_n[4];

    /* disc and memory-card I/O (rt_io_begin/rt_io_end), with a clock and
     * clock_hz: host time, bytes and calls per kind (RT_IO_*), and one
     * "slow io" log line per call that took 100 ms or more */
    uint64_t clock_hz;
    uint64_t io_ticks[2], io_bytes[2];
    uint32_t cd_delay;      /* Ps2rtConfig's */
    uint32_t io_calls[2], io_slow;

    /* for the stall sampler (ps2rt_sample_end): EE syscalls so far, the
     * last one's number and address */
    uint32_t syscalls;
    int32_t  last_syscall;
    uint32_t last_syscall_pc;
} Rt;

extern Rt rt;

/* ---- address helpers ------------------------------------------------- */
/* host pointer for len bytes of EE memory at addr (RAM in any mirror, or the
 * scratchpad); NULL if not plain memory */
uint8_t *rt_ptr(uint32_t addr, uint32_t len);
uint32_t rt_rd32(uint32_t addr);
void     rt_wr32(uint32_t addr, uint32_t v);
void     rt_rdmem(void *dst, uint32_t addr, uint32_t len);
void     rt_wrmem(uint32_t addr, const void *src, uint32_t len);
/* NUL-terminated guest string into buf */
void     rt_rdstr(char *buf, size_t cap, uint32_t addr);

/* return value / arguments of the EE ABI (8 register arguments) */
#define RT_ARG(c, i)  ((c)->r[4 + (i)].w[0])
#define RT_SARG(c, i) ((c)->r[4 + (i)].sw[0])
static inline void rt_ret(EECtx *c, int32_t v)
{
    c->r[2].d[0] = (uint64_t)(int64_t)v;
}

/* ---- modules ------------------------------------------------------------ */
/* sched.c */
void rt_sched_init(void);
void rt_sched_run(void);              /* until rt.quit */
void rt_thread_init_main(void);
RtThread *rt_thread_get(int tid);
int  rt_thread_id(RtThread *t);
void rt_block(int wait_type, int wait_id);   /* current thread waits */
void rt_make_ready(RtThread *t);
void rt_reschedule(void);                    /* switch if a better thread */
void rt_yield_to_sched(void);
void rt_poll(EECtx *ctx);                    /* poll point */
void rt_call_guest(uint32_t func, uint32_t gp, uint32_t a0, uint32_t a1,
                   uint32_t a2, uint32_t *ret);  /* in interrupt context */
void rt_events(void);                        /* run due events */
void rt_update_next_event(void);
int  rt_irq_pending(void);
void rt_soft_changed(void);     /* alarms or RPC callbacks changed */
void rt_deliver_irqs(void);
void rt_exit_current_thread(int delete_it);
void rt_thread_prepare(RtThread *t, uint32_t arg);
void rt_loop_event(EECtx *ctx);
void rt_dump_threads(void);

/* kernel.c */
void rt_kernel_init(void);
void rt_kernel_syscall(EECtx *ctx, int32_t num);

/* hw.c */
void     rt_hw_init(void);
uint64_t rt_hw_read(EECtx *ctx, uint32_t addr, int size);
void     rt_hw_write(EECtx *ctx, uint32_t addr, uint64_t v, int size);
uint64_t rt_gs_read(uint32_t addr);
void     rt_gs_write(uint32_t addr, uint64_t v);
void     rt_hw_vblank_start(void);
void     rt_hw_vblank_end(void);
void     rt_hw_events(void);
uint64_t rt_hw_next_event(void);
void     rt_intc_raise(int cause);
void     rt_dmac_set_cis(int ch);

/* dma.c */
void rt_dma_kick(int ch);
void rt_dma_fifo_write(int which, const uint8_t *qw);   /* 0 VIF0 1 VIF1 2 GIF */

/* record.c */
void rt_frame_end(void);         /* at each vblank: index, frame callback */
void rt_rec_close(void);

/* gsvu.c */
void rt_gsvu_init(void);
void rt_gsvu_close(void);
void rt_gif(int path, const uint8_t *p, uint32_t nqw);
void rt_vif(int unit, const uint8_t *p, uint32_t nbytes, uint32_t ee_addr);
int rt_vif1_own(void);      /* VIF1's data is parsed on the VU thread: */
void rt_vif1_put(const uint8_t *p, uint32_t nbytes, uint32_t ee_addr);
void rt_gs_priv_write(uint32_t off, uint64_t v);
void rt_gs_vsync(void);
/* frame skip (gsvu.c): a DISPFB change (the new value), a vblank */
void rt_fs_flip(uint64_t v);
void rt_fs_vblank(void);
void rt_gs_frame_stats(unsigned out[4]);
void rt_vu1_start(uint32_t addr);
uint64_t rt_gs_priv_read(uint32_t off);
void rt_gsvu_sync(void);            /* threaded: wait for the GS side */
void rt_gsvu_vu_sync(void);         /* threaded: wait for the VU thread */
void rt_gsvu_irq_check(void);       /* end of a DMA kick or FIFO write */

/* sif.c / iop servers */
void rt_sif_init(void);
void rt_sif_dma(uint32_t list, int count);
int  rt_rpc_call(uint32_t sid, uint32_t fno, uint8_t *send, uint32_t ssize,
                 uint8_t *recv, uint32_t rsize, uint32_t send_addr,
                 uint32_t recv_addr);
uint32_t rt_iop_alloc(uint32_t size);
void     rt_iop_free(uint32_t addr);

/* pad.c */
int  rt_pad_load_script(const char *path);
void rt_pad_vblank(void);
int  rt_pad_rpc(uint32_t sid, uint32_t fno, uint8_t *send, uint32_t ssize,
                uint8_t *recv, uint32_t rsize);
int  rt_cd_rpc(uint32_t sid, uint32_t fno, uint8_t *send, uint32_t ssize,
               uint8_t *recv, uint32_t rsize);

/* sound.c: the sound RPC servers on the software SPU2 (spu2.c) */
void rt_sound_init(void);
void rt_sound_vblank(void);      /* render up to now, hand the field out */
void rt_sound_close(void);
int  rt_sound_rpc(uint32_t sid, uint32_t fno, uint8_t *send, uint32_t ssize,
                  uint8_t *recv, uint32_t rsize);

/* memcard.c: MCSERV and the card in slot 1 (dir NULL: no card) */
void rt_mc_init(const char *dir);
int  rt_mc_rpc(uint32_t sid, uint32_t fno, uint8_t *send, uint32_t ssize,
               uint8_t *recv, uint32_t rsize);

/* cdvd.c: timing of host file I/O. t0 = rt_io_begin() (0 without a
 * clock), then rt_io_end(kind, t0, bytes, what...) adds the call to
 * rt.io_* and logs it when it took >= 100 ms; "what" is formatted only
 * then */
enum { RT_IO_DISC, RT_IO_MC };
uint64_t rt_io_begin(void);
void rt_io_end(int kind, uint64_t t0, uint32_t bytes, const char *fmt, ...);

/* cdvd.c */
int  rt_cd_init(const char *disc_dir);
int  rt_cd_search(const char *name, uint32_t *lsn, uint32_t *size);
int  rt_cd_read(uint32_t lsn, uint32_t sectors, uint8_t *dst);
/* sceCdRead's reads beside the EE: rt_cd_start() returns 0 when the read is
 * done already, else the cycles to wait before asking rt_cd_ready(), which
 * is 1 once the data is in memory; rt_cd_finish() waits for it */
void     rt_cd_thread_init(void);
void     rt_cd_thread_exit(void);
uint32_t rt_cd_start(uint32_t lsn, uint32_t sectors, uint8_t *dst);
int      rt_cd_ready(void);
void     rt_cd_finish(void);
/* 1 once after a read that was begun and not finished */
uint32_t rt_cd_taken(void);
/* host path of a disc file ("cdrom0:\X\Y.Z;1" or "\X\Y.Z;1"), case-insensitive */
int  rt_cd_host_path(const char *name, char *out, size_t cap);

/* stall reports (platform watchdog) */
void rt_gsvu_diag(char *buf, size_t n);
const char *rt_gsvu_ev_name(const void *e);
void rt_sound_diag(char *buf, size_t n, const void **ev);

#endif /* PS2RT_RT_H */
