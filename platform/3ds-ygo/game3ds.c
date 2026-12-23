/*
 * game3ds.c -- the recompiled Yu-Gi-Oh! CMC on the New 3DS: ps2rt's host.
 *
 * Display: the GS model renders in software (gs/); once per game frame
 * (the first DISPFB flip after a frame step), the displayed picture is
 * sampled (nearest) at 320x240 by gs_readback_display_scaled -- 4:3,
 * pillarboxed -- into the top screen's BGR8 framebuffer. No host vsync wait: the game runs on virtual time and as
 * fast as the CPU allows.
 *
 * Input: 3DS buttons -> PS2 pad bits each vblank (A CROSS, B CIRCLE,
 * X TRIANGLE, Y SQUARE, L/R L1/R1, ZL/ZR L2/R2, D-pad, START, SELECT,
 * Circle Pad left stick, C-Stick right stick). START+SELECT together quit.
 * An input script (ps2rt/pad.c format) in sdmc:/ygocmc_input.txt is
 * played on top, for unattended runs.
 *
 * Sound: ps2rt's SPU2 mixer hands over each field's 800/801 stereo frames
 * at 48 kHz (sound_out.h); they are copied into a ring of ndsp wave
 * buffers, one per field, queued at most SND_BUFS fields ahead (a field is
 * dropped when the ring is full). Below full speed the sound is made
 * longer at the same pitch (snd_stretch.h). Without the DSP firmware
 * (sdmc:/3ds/dspfirm.cdc) the game runs silent.
 *
 * Memory card: slot 1 is the directory sdmc:/ygocmc_save/mc0 (ps2rt/
 * memcard.c through rt_fs, created when missing; an empty card makes the
 * game offer to create its system save data -- A answers yes).
 *
 * Speed: once a real second, the game's vsyncs per second and the host
 * time split (EE code and the rest of the runtime / VU programs / GS
 * raster / display readback / scale+present) go to the bottom screen and
 * to the log (stdout, sdmc:/ygocmc_log.txt).
 *
 * Threads: by default, or with "threads=2" in sdmc:/ygocmc_config.txt (and the GS on the
 * GPU), VIF1 and VU1 run on a second thread on core 2 (core 1 if core 2 is
 * not available), fed by ps2rt's queue (ps2rt/gsvu.c, docs/ygo/threads.md);
 * what they send the GS -- the GIF, the GS front end, every citro3d call
 * and the present -- goes through a second queue to the GS stage, a third
 * thread ("gscore=1", the default: core 1, the system core, at up to 89 %
 * of its time, "core1limit=N" for another share, 5-89; "gscore=2":
 * core 2 below the VU thread's priority, which in Azahar halves the 3D
 * screens' speed). "vucore=1" puts the VU thread on core 1 instead (89 %
 * of it asked for, 80 % if refused) and, unless "gscore" says otherwise,
 * the GS thread alone on core 2.
 * "gsthread=0" runs the GS stage on the main thread while the EE waits,
 * as before. "threads=1" (or the software GS) keeps everything on the
 * main thread, in order.
 */
#include <3ds.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "gs.h"
#include "ps2rt.h"
#include "rt.h"
#include "sound_out.h"
#include "snd_stretch.h"
#include "ygo_game.h"
#include "gs_hw.h"
#include "gs_pica.h"
#include "bottom3ds.h"
#include "ygo_pmu.h"
#include "vu_state.h"
#include "vu_hle.h"

extern int ygo_prof_by_mark;
extern unsigned ygo_prof_at;
extern volatile int ygo_prof_mark;
void ygo_prof_start(void);

#define INPUT_SCRIPT "sdmc:/ygocmc_input.txt"

/* libctru panics with svcBreak (GPUCMD_AddInternal on a full GPU command
 * buffer, ...): the app links with --wrap=svcBreak (ygo3ds/Makefile), so
 * the reason and the caller reach the log before the break */
void __real_svcBreak(UserBreakType reason);
void __wrap_svcBreak(UserBreakType reason)
{
    u32 *buf, size = 0, off = 0;
    GPUCMD_GetBuffer(&buf, &size, &off);
    printf("svcBreak(%d) called from %p (GPU command buffer %lu of %lu "
           "words); vsync %u\n", (int)reason, __builtin_return_address(0),
           (unsigned long)off, (unsigned long)size,
           (unsigned)rt.vsync_count);
    ygo_log_sync();
    __real_svcBreak(reason);
}
/* the memory card in slot 1 (ps2rt/memcard.c, created when missing):
 * beside the disc folder, not in it -- cdvd.c maps every file under
 * sdmc:/YGOCMC/ onto the virtual disc */
#define MEMCARD_DIR  "sdmc:/ygocmc_save/mc0"

#define TOP_W 400
#define TOP_H 240
#define PIC_W 320                       /* 4:3 */
#define PIC_X ((TOP_W - PIC_W) / 2)

#define TICKS_PER_SEC ((u64)SYSCLOCK_ARM11)

static PrintConsole *s_bottom;
static uint8_t *s_rgba;                 /* GS_OUT_W x GS_OUT_H RGBA8 */
static int s_running;

/* pad state, refreshed each vblank */
static uint16_t s_buttons;
static uint8_t s_sticks[4] = { 0x80, 0x80, 0x80, 0x80 };

/* presentation */
static uint32_t s_last_flips = ~0u, s_last_steps = ~0u, s_last_present_vsync;
static uint64_t s_t_readback, s_t_present;
static unsigned s_presents;
/* how evenly the pictures come: the time from one present to the next
 * (the GS thread writes, the once-a-second report reads) */
#define PACE_N 7
static const unsigned pace_ms[PACE_N - 1] = { 25, 42, 58, 75, 108, 158 };
static struct { unsigned n[PACE_N]; u32 max; uint64_t sum, jit; } s_pace;

static void pace_tick(void)
{
    static u64 last;
    static u32 gap0;
    u64 t = svcGetSystemTick();
    u64 d = t - last;
    if (last && d < 2u * SYSCLOCK_ARM11) {
        u32 gap = (u32)d;
        unsigned k = 0;
        while (k < PACE_N - 1 && gap > pace_ms[k] * (SYSCLOCK_ARM11 / 1000u))
            k++;
        s_pace.n[k]++;
        s_pace.sum += gap;
        s_pace.jit += gap > gap0 ? gap - gap0 : gap0 - gap;
        if (gap > s_pace.max)
            s_pace.max = gap;
        /* a late picture, and what the threads did since the last one (a wait
         * still going on is not in it) */
        static unsigned told;
        static uint64_t w0, v0, g0;
        static u32 kb0;
        const uint64_t w = rt.prof_wait, v = rt.prof_gs_idle, g = rt.prof_gss_idle;
        const u32 kb = (u32)(gs_hw_stats()->tex_bytes >> 10);
        if (gap > 72u * (SYSCLOCK_ARM11 / 1000u) && told < 600u) {
            told++;
            printf("late picture at vsync %u: %.0f ms; main waited %.0f, VU thread idle %.0f, GS thread "
                   "idle %.0f, textures made %u KB\n", (unsigned)rt.vsync_count,
                   (double)gap * 1000.0 / SYSCLOCK_ARM11, (double)(w - w0) * 1000.0 / SYSCLOCK_ARM11,
                   (double)(v - v0) * 1000.0 / SYSCLOCK_ARM11, (double)(g - g0) * 1000.0 / SYSCLOCK_ARM11,
                   (unsigned)(kb - kb0));
        }
        w0 = w, v0 = v, g0 = g, kb0 = kb;
        gap0 = gap;
    }
    last = t;
}

/* step_auto: fields with three a frame, and how often it went there */
static unsigned s_step_fields3, s_step_turns;

static void pace_report(void)
{
    static unsigned n0[PACE_N];
    static uint64_t sum0, jit0;
    unsigned d[PACE_N], n = 0;
    uint64_t sum = s_pace.sum, jit = s_pace.jit;
    for (int k = 0; k < PACE_N; k++) {
        unsigned x = s_pace.n[k];
        d[k] = x - n0[k];
        n0[k] = x;
        n += d[k];
    }
    if (n)
        printf("  pictures last s: %u, apart avg %.1f ms, max %.1f, change from one to the "
               "next avg %.1f; <25 ms %u, <42 %u, <58 %u, <75 %u, <108 %u, <158 %u, more %u\n",
               n, (double)(sum - sum0) * 1000.0 / SYSCLOCK_ARM11 / n,
               (double)s_pace.max * 1000.0 / SYSCLOCK_ARM11,
               (double)(jit - jit0) * 1000.0 / SYSCLOCK_ARM11 / n,
               d[0], d[1], d[2], d[3], d[4], d[5], d[6]);
    sum0 = sum;
    jit0 = jit;
    s_pace.max = 0;
}

/* the GS on the GPU (gs_pica.c) unless R is held at boot or
 * sdmc:/ygocmc_config.txt says "gs=sw" */
static int s_hw;
#define CONFIG_FILE "sdmc:/ygocmc_config.txt"
#define TEXPACK_FILE "sdmc:/ygocmc_texpack.bin"   /* tools/ygo_texpack.py */
#define MAX_SHOTS 32
static uint32_t s_shots[MAX_SHOTS];
/* "taps=V:X:Y,...": bottom-screen taps at those vsyncs (tests) */
static struct { uint32_t v; int16_t x, y; } s_taps[32];
static int s_ntaps, s_tap_next;
static int s_nshots, s_shot_next;

/* the GS side on its own thread (config "threads=2"): ps2rt's callbacks */
static Thread s_gs_th;
static int s_gs_core = -1;
static void (*s_gs_fn)(void *arg);
static void *s_gs_arg;

static void set_fpscr(void);

#ifndef YGO_REV
#define YGO_REV "unknown revision"     /* the Makefile's: the git commit */
#endif

/* for stall reports: which event each thread waits for (0 main, 1 VU
 * thread, 2 GS thread, 3 sound thread), and how many waits it has done */
static __thread int t_slot;
/* the core each thread (t_slot) was last seen on: at its start and at
 * each event wait; logged with the event waits */
static volatile s32 s_th_cpu[5] = { -1, -1, -1, -1, -1 };
static void *volatile s_ev_at[5];
static volatile u32 s_ev_n[5];


/* core 1 (the system core) for an application thread: its share of the
 * core is APT_SetAppCpuTimeLimit's percentage. s_core1_want (config
 * "core1limit=N"; 0: 80) is asked for first, 80
 * if that is refused; set once, the value granted is logged */
static int s_core1_want, s_core1_set;

/* Luma3DS's option "Redirect app. syscore threads to core2" turns every
 * application thread asked for on core 1 into one on core 2 and ignores
 * the CPU time limit (it reads back 0): the VU, GS and sound threads then
 * all share core 2 (run 23). Luma lets an application opt out: kernel
 * state 0x10080, read back as system info 0x10000/0x181. It is global
 * until a reboot. At exit (core1_exit) the time limit goes back to 0 first:
 * with the redirection on, Luma's pm ignores every change of the limit, its
 * own reset before the next application included (setAppCpuTimeLimit in
 * sysmodules/pm), and core 1 would stay time-shared with no application
 * (run 26: a kernel panic on core 1 as the game closed). Where the limit
 * does not read back 0 the switch stays as the game set it: pm then resets
 * the limit itself, and Luma's option is back after a reboot.
 * "core1redirect=1" leaves Luma's option alone */
static int s_keep_redirect;

static int s_unredirected;              /* the switch is ours to put back */

/* the run's end (no thread of ours is on core 1 any more: the GS thread is
 * joined), and at exit for a fatal error; once */
static void core1_exit(void)
{
    static int done;
    if (!s_core1_set || done)
        return;
    done = 1;
    u32 left = ~0u;
    Result r = APT_SetAppCpuTimeLimit(0);
    Result g = APT_GetAppCpuTimeLimit(&left);
    svcSleepThread(20000000);           /* a period or more of the time share */
    int back = s_unredirected && R_SUCCEEDED(g) && left == 0;
    if (back)
        svcKernelSetState(0x10080, 0, 0, 0);
    printf("core 1: at exit the time limit set to 0 (0x%08lx), now %ld %%; "
           "Luma3DS thread redirection %s\n", (unsigned long)r, (long)left,
           back ? "put back" : s_unredirected ? "left off until a reboot"
                                              : "untouched");
    fflush(stdout);
}

static void core1_unredirect(void)
{
    s64 off = 0;
    bool n3ds = false;
    if (s_keep_redirect || R_FAILED(APT_CheckNew3DS(&n3ds)) || !n3ds)
        return;
    if (svcGetSystemInfo(&off, 0x10000, 0x181) != 0) {
        printf("core 1: no Luma3DS thread redirection switch\n");
        return;
    }
    if (off) {
        printf("core 1: Luma3DS thread redirection already off\n");
        return;
    }
    Result r = svcKernelSetState(0x10080, 1, 0, 0);
    if (R_SUCCEEDED(r))
        s_unredirected = 1;
    s64 now = 0;
    svcGetSystemInfo(&now, 0x10000, 0x181);
    printf("core 1: Luma3DS thread redirection to core 2 %s (0x%08lx)\n",
           now ? "turned off until exit" : "NOT turned off", (unsigned long)r);
}

static void core1_limit(void)
{
    if (s_core1_set)
        return;
    s_core1_set = 1;
    core1_unredirect();
    u32 want = (u32)s_core1_want;
    Result r = APT_SetAppCpuTimeLimit(want);
    if (R_FAILED(r) && want > 80) {
        /* APT refuses more than 80 by itself (0xe0e01bf4; pm's own refusal
         * is 0xd8e05bf4); pm takes up to the exheader's MaxCpu (app.rsf) */
        Result a = r;
        r = pmAppInit();
        if (R_SUCCEEDED(r)) {
            r = PMAPP_SetAppResourceLimit(want);
            pmAppExit();
        }
        printf("core 1: %lu %%: APT refused (0x%08lx), pm:app %s (0x%08lx)\n",
               (unsigned long)want, (unsigned long)a,
               R_SUCCEEDED(r) ? "accepted" : "refused", (unsigned long)r);
    }
    if (R_FAILED(r) && want != 80) {
        printf("core 1: APT_SetAppCpuTimeLimit(%lu) refused (0x%08lx), asking for 80\n",
               (unsigned long)want, (unsigned long)r);
        want = 80;
        r = APT_SetAppCpuTimeLimit(want);
    }
    if (R_SUCCEEDED(r) || s_unredirected)
        atexit(core1_exit);
    u32 got = 0;
    if (R_FAILED(APT_GetAppCpuTimeLimit(&got)))
        got = R_SUCCEEDED(r) ? want : 0;
    printf("core 1: limit %lu %% %s (0x%08lx), now %lu %%\n",
           (unsigned long)want, R_SUCCEEDED(r) ? "accepted" : "refused", (unsigned long)r,
           (unsigned long)got);
}

/* "coretest=1": at boot, spin threads count for 250 ms on core 1 alone,
 * core 2 alone, then both at once (the VU and GS threads' priorities):
 * two cores of their own give each the same count together as alone */
static volatile u32 s_ct_go, s_ct_stop;
static volatile u64 s_ct_n[2];
static volatile s32 s_ct_cpu[2];

static void ct_spin(void *arg)
{
    int i = (int)(intptr_t)arg;
    s_ct_cpu[i] = svcGetProcessorID();
    while (!s_ct_go)
        ;
    u64 n = 0;
    while (!s_ct_stop)
        n++;
    s_ct_n[i] = n;
}

static void core_test_one(const int *cores, int nc, u64 *out, s32 *cpu)
{
    s32 prio = 0x30;
    Thread th[2] = { NULL, NULL };
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    s_ct_go = s_ct_stop = 0;
    for (int i = 0; i < nc; i++) {
        s_ct_n[i] = 0;
        s_ct_cpu[i] = -1;
        /* core 2 above core 1, as the VU thread above the GS thread */
        th[i] = threadCreate(ct_spin, (void *)(intptr_t)i, 16 * 1024,
                             cores[i] == 2 ? prio : prio + 1, cores[i], false);
    }
    svcSleepThread(20 * 1000000LL);
    s_ct_go = 1;
    svcSleepThread(250 * 1000000LL);
    s_ct_stop = 1;
    for (int i = 0; i < nc; i++) {
        out[i] = 0;
        cpu[i] = -1;
        if (!th[i])
            continue;
        threadJoin(th[i], U64_MAX);
        threadFree(th[i]);
        out[i] = s_ct_n[i];
        cpu[i] = s_ct_cpu[i];
    }
}

static void core_test(void)
{
    static const int c1[1] = { 1 }, c2[1] = { 2 }, c12[2] = { 1, 2 };
    u64 a, b, t[2];
    s32 ca, cb, ct[2];
    core1_limit();
    core_test_one(c1, 1, &a, &ca);
    core_test_one(c2, 1, &b, &cb);
    core_test_one(c12, 2, t, ct);
    printf("coretest: 250 ms of counting (millions): core 1 alone %.1f (ran on %d), "
           "core 2 alone %.1f (on %d), together core 1 %.1f (on %d) core 2 %.1f (on %d)\n",
           (double)a / 1e6, (int)ca, (double)b / 1e6, (int)cb, (double)t[0] / 1e6, (int)ct[0],
           (double)t[1] / 1e6, (int)ct[1]);
}

static void gs_entry(void *unused)
{
    (void)unused;
    t_slot = 1;
    s_th_cpu[1] = svcGetProcessorID();
    set_fpscr();                        /* FPSCR is per thread */
    s_gs_fn(s_gs_arg);
}

/* the VU thread's core ("vucore=1": core 1 first, then 2; default 2,
 * then 1) */
static int s_vu_want = 2;

static int th_start(void (*fn)(void *arg), void *arg)
{
    int cores[2] = { s_vu_want, s_vu_want == 1 ? 2 : 1 };
    s32 prio = 0x30;
    s_gs_fn = fn;
    s_gs_arg = arg;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    for (size_t i = 0; i < sizeof cores / sizeof cores[0]; i++) {
        if (cores[i] == 1)
            core1_limit();
        s_gs_th = threadCreate(gs_entry, NULL, 512 * 1024, prio, cores[i],
                               false);
        if (s_gs_th) {
            s_gs_core = cores[i];
            printf("VU thread: core %d, priority 0x%x\n", cores[i],
                   (unsigned)prio);
            return 0;
        }
        printf("VU thread: core %d refused\n", cores[i]);
    }
    return -1;
}

static void th_join(void)
{
    threadJoin(s_gs_th, U64_MAX);
    threadFree(s_gs_th);
    s_gs_th = NULL;
}

/* the threads' events: one-shot. A LightEvent by default; "evpoll=N"
 * (microseconds): a flag the waiter polls, sleeping N us between looks,
 * so a signal is a store and no kernel call. For tests: the ~27 ms a
 * signal took in run 21 was the VU thread running, on the same core (see
 * core1_unredirect). Signals timed by the signalling thread (prof) */
typedef struct {
    LightEvent le;
    u32 flag;
} Ev;
static u32 s_ev_poll_us;
static volatile u32 s_ev_quit;  /* after the run: pollers park for good (the
                                 * detached sound thread would otherwise poll
                                 * its event as the process ends: run 22A's
                                 * data abort at exit) */
static volatile u32 s_sig_n[5];
static volatile u64 s_sig_t[5], s_sig_max[5];

static void *ev_new(void)
{
    Ev *e = (Ev *)malloc(sizeof *e);
    if (e) {
        LightEvent_Init(&e->le, RESET_ONESHOT);
        e->flag = 0;
    }
    return e;
}

static void ev_signal(void *p)
{
    Ev *e = (Ev *)p;
    if (s_ev_poll_us) {
        __atomic_store_n(&e->flag, 1, __ATOMIC_SEQ_CST);
        return;
    }
    u64 t0 = svcGetSystemTick();
    LightEvent_Signal(&e->le);
    u64 d = svcGetSystemTick() - t0;
    int k = t_slot;
    s_sig_n[k]++;
    s_sig_t[k] += d;
    if (d > s_sig_max[k])
        s_sig_max[k] = d;
}

static void ev_wait(void *p)
{
    Ev *e = (Ev *)p;
    int k = t_slot;
    s_th_cpu[k] = svcGetProcessorID();
    s_ev_at[k] = e;
    if (s_ev_poll_us) {
        while (!__atomic_exchange_n(&e->flag, 0, __ATOMIC_SEQ_CST)) {
            if (s_ev_quit)
                for (;;)
                    svcSleepThread(INT64_MAX);
            svcSleepThread((s64)s_ev_poll_us * 1000);
        }
    } else {
        LightEvent_Wait(&e->le);
    }
    s_ev_at[k] = NULL;
    s_ev_n[k]++;
}

/* the GS stage's thread ("gsthread=1", the default with threads=2): on
 * core s_gss_want (1, the default: the system core, core1_limit(); 2:
 * below the VU thread's priority, so VU1 -- which the EE waits for --
 * keeps the core whenever it has work; alone there with vucore=1), the
 * other one if refused. 0 until the config is read: then the core the VU
 * thread does not ask for first */
static Thread s_gss_th;
static int s_gss_core = -1, s_gss_want;
static void (*s_gss_fn)(void *arg);
static void *s_gss_arg;

static void gss_entry(void *unused)
{
    (void)unused;
    t_slot = 2;
    s_th_cpu[2] = svcGetProcessorID();
    set_fpscr();                        /* as the main thread's GS work */
    s_gss_fn(s_gss_arg);
}

static int th_start_gs(void (*fn)(void *arg), void *arg)
{
    int cores[2] = { s_gss_want, s_gss_want == 1 ? 2 : 1 };
    s32 prio = 0x30;
    s_gss_fn = fn;
    s_gss_arg = arg;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    for (int i = 0; i < 2; i++) {
        if (cores[i] == 1)
            core1_limit();
        /* a lower priority (higher number) than the VU thread's */
        s_gss_th = threadCreate(gss_entry, NULL, 256 * 1024, prio + 1,
                                cores[i], false);
        if (s_gss_th) {
            s_gss_core = cores[i];
            printf("GS thread: core %d, priority 0x%x\n", cores[i],
                   (unsigned)(prio + 1));
            return 0;
        }
        printf("GS thread: core %d refused\n", cores[i]);
    }
    return -1;
}

static void th_join_gs(void)
{
    threadJoin(s_gss_th, U64_MAX);
    threadFree(s_gss_th);
    s_gss_th = NULL;
}

/* the sound mixer's thread ("sndthread=0" turns it off): on the VU
 * thread's core above its priority, so a field's mixing (~5 % of a core)
 * is never late behind VU1 work; that core has had ~10 % idle since the
 * texture data went by reference */
static int s_snd_thread = 1;
static Thread s_snd_th;
static void (*s_snd_fn)(void *arg);

static void snd_entry(void *unused)
{
    (void)unused;
    t_slot = 3;
    s_th_cpu[3] = svcGetProcessorID();
    set_fpscr();
    s_snd_fn(NULL);
}

static int th_start_snd(void (*fn)(void *arg), void *arg)
{
    s32 prio = 0x30;
    (void)arg;
    if (!s_snd_thread || s_gs_core < 0)
        return -1;
    s_snd_fn = fn;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    s_snd_th = threadCreate(snd_entry, NULL, 64 * 1024, prio - 1, s_gs_core,
                            true);
    if (!s_snd_th) {
        printf("sound thread: core %d refused\n", s_gs_core);
        return -1;
    }
    printf("sound thread: core %d, priority 0x%x\n", s_gs_core,
           (unsigned)(prio - 1));
    return 0;
}

/* the disc's thread ("cdasync=0" turns it off): on the main thread's core
 * above its priority, as the log's; it waits for the SD card without the
 * CPU and copies 256 KB at a time */
static int s_cd_async = 1;
static Thread s_io_th;
static void (*s_io_fn)(void *arg);

static void io_entry(void *unused)
{
    (void)unused;
    t_slot = 4;
    s_io_fn(NULL);
}

static int th_start_io(void (*fn)(void *arg), void *arg)
{
    s32 prio = 0x30;
    (void)arg;
    if (!s_cd_async)
        return -1;
    s_io_fn = fn;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    s_io_th = threadCreate(io_entry, NULL, 32 * 1024,
                           prio > 0x18 ? prio - 1 : prio, 0, false);
    printf(s_io_th ? "disc thread: core 0\n" : "disc thread: refused\n");
    return s_io_th ? 0 : -1;
}

static void th_join_io(void)
{
    threadJoin(s_io_th, U64_MAX);
    threadFree(s_io_th);
    s_io_th = NULL;
}

static const Ps2rtThreadOps s_threads = {
    th_start, th_join, ev_new, ev_signal, ev_wait, th_start_gs, th_join_gs,
    th_start_snd, th_start_io, th_join_io
};

/* With the GS stage on its own thread, citro3d is used from that thread:
 * before APT suspends the application (HOME, sleep, exit: the GPU right
 * is given up, citro3d's own hook waits for the GPU), the GS side
 * finishes everything queued, so nothing draws while it is suspended
 * (nothing new is queued: the EE is in aptMainLoop). Registered after
 * C3D_Init, so it runs before citro3d's hook. */
static aptHookCookie s_apt_cookie;

static void apt_hook(APT_HookType hook, void *param)
{
    (void)param;
    if (hook == APTHOOK_ONSUSPEND || hook == APTHOOK_ONSLEEP ||
        hook == APTHOOK_ONEXIT)
        ps2rt_gs_sync();
}

/* the once-a-second report */
typedef struct Snap {
    uint64_t tick, vu, gs, gs_in_vu, readback, present, snd, gpu_wait, draws;
    uint64_t wait, idle, ee_idle, gss_idle;
    uint64_t wait_site[4];          /* rt.prof_wait by where (RT_WAIT_*) */
    uint32_t wait_n[4];
    uint64_t vu_q2;                 /* rt.prof_vu_q2: the VU thread's waits for q2 room */
    uint32_t vsync, steps, flips;
    unsigned presents;
    GSPicaStats pica;
    GSHwStats hw;                   /* GPU GS: the front end's counters */
    uint64_t cat[GS_CAT_N], cat_sw; /* prof>=1: the GS stage by part (gs.h) */
    uint64_t rec[16], rec_other[16];  /* and by q2 record (rt.prof_rec) */
    uint32_t rec_n[16];
    uint64_t gapb[4], gap_after[16], gap_sig;   /* rt.prof_gap* */
    uint32_t gapb_n[4];
    uint64_t vif1;                  /* prof>=1, threads=2: the VIF1 parser */
    uint64_t trx;                   /* host->local transfer bytes */
    uint64_t tp_hits, tp_bytes, tp_misses, tp_fails;   /* gs_tp_stats */
    uint64_t tp_skips, tp_hinted, tp_learnt, tp_lazy, tp_puts;
    uint64_t io_ticks[2], io_bytes[2];  /* disc, memory card (rt.io_*) */
    uint32_t io_calls[2];
} Snap;
static Snap s_prev, s_first;

/* ---- sound ------------------------------------------------------------ */

#define SND_BUFS   8
#define SND_FRAMES SS_OUT               /* the most frames of a buffer */

static ndspWaveBuf s_wave[SND_BUFS];
static int16_t *s_pcm;                  /* linear memory, SND_BUFS fields */
static int s_snd_on, s_snd_next;
static uint64_t s_t_sink;
static unsigned s_snd_drops;
/* "sndstretch=0" turns the stretching off (snd_stretch.h) */
static int s_snd_stretch = 1;
static SndStretch s_ss;
static volatile uint32_t s_snd_dry, s_snd_added;    /* fields that found the DSP without sound */

/* the frames the DSP still has to play */
static uint32_t snd_queued(void)
{
    uint32_t q = 0, pos = 0;
    for (int i = 0; i < SND_BUFS; i++) {
        int st = s_wave[i].status;
        if (st == NDSP_WBUF_PLAYING)
            pos = ndspChnGetSamplePos(0);
        if (st == NDSP_WBUF_QUEUED || st == NDSP_WBUF_PLAYING)
            q += s_wave[i].nsamples;
    }
    return q > pos ? q - pos : 0;
}

static void snd_sink(const int16_t *lr, uint32_t frames, void *user)
{
    (void)user;
    uint64_t t0 = svcGetSystemTick();
    static uint64_t last;
    static float pace = 1.0f;           /* real time a field over a field's, a mean */
    while (frames) {
        uint32_t n = frames > SS_IN ? SS_IN : frames;
        uint32_t queued = snd_queued();
        ndspWaveBuf *w = &s_wave[s_snd_next];
        float r = (float)(t0 - last) * (float)SND_OUT_RATE / ((float)SYSCLOCK_ARM11 * (float)n);
        pace += 0.08f * ((r < 3.0f ? r : 3.0f) - pace);
        last = t0;
        s_snd_dry += queued == 0;
        if (w->status == NDSP_WBUF_QUEUED || w->status == NDSP_WBUF_PLAYING) {
            s_snd_drops++;
            break;
        }
        int16_t *dst = s_pcm + (size_t)s_snd_next * SND_FRAMES * 2;
        uint32_t m = n;
        if (s_snd_stretch)
            m = snd_stretch(&s_ss, lr, n, snd_owed(n, pace, queued), dst);
        else
            memcpy(dst, lr, n * 4);
        s_snd_added += m - n;
        DSP_FlushDataCache(dst, m * 4);
        w->data_pcm16 = dst;
        w->nsamples = m;
        ndspChnWaveBufAdd(0, w);
        s_snd_next = (s_snd_next + 1) % SND_BUFS;
        lr += 2 * n;
        frames -= n;
    }
    s_t_sink += svcGetSystemTick() - t0;
}

static void snd_init(void)
{
    if (R_FAILED(ndspInit())) {
        printf("sound: ndspInit failed (no sdmc:/3ds/dspfirm.cdc?), "
               "running silent\n");
        return;
    }
    s_pcm = (int16_t *)linearAlloc(SND_BUFS * SND_FRAMES * 4);
    if (!s_pcm) {
        printf("sound: no linear memory, running silent\n");
        ndspExit();
        return;
    }
    float mix[12] = { 1.0f, 1.0f };
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(0);
    ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
    ndspChnSetRate(0, (float)SND_OUT_RATE);
    ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
    ndspChnSetMix(0, mix);
    memset(s_wave, 0, sizeof s_wave);
    for (int i = 0; i < SND_BUFS; i++)
        s_wave[i].status = NDSP_WBUF_DONE;
    snd_out_set_sink(snd_sink, NULL);
    s_snd_on = 1;
    printf("sound: ndsp, %d Hz stereo, %d buffers, stretched when the game is slow: %d\n",
           SND_OUT_RATE, SND_BUFS, s_snd_stretch);
}

static void snd_exit(void)
{
    if (!s_snd_on)
        return;
    snd_out_set_sink(NULL, NULL);
    ndspChnReset(0);
    ndspExit();
    linearFree(s_pcm);
    s_snd_on = 0;
    printf("sound: %u fields dropped (ring full)\n", s_snd_drops);
}

static uint64_t clock_ticks(void)
{
    return svcGetSystemTick();
}

/* ---- memory ------------------------------------------------------------- */

extern char __start__[], __end__[];
extern char *fake_heap_start, *fake_heap_end;

void ygo_game_report_memory(const char *when)
{
    struct mallinfo mi = mallinfo();
    char *brk = (char *)sbrk(0);
    unsigned heap_total = (unsigned)(fake_heap_end - fake_heap_start);
    unsigned heap_free = (unsigned)(fake_heap_end - brk) +
                         (unsigned)mi.fordblks;
    printf("memory (%s): image %u KB (code+data+bss), APPLICATION region "
           "%u KB, %u KB unallocated; heap %u KB, %u KB free; linear "
           "%u KB free\n", when,
           (unsigned)((__end__ - __start__) >> 10),
           (unsigned)(osGetMemRegionSize(MEMREGION_APPLICATION) >> 10),
           (unsigned)(osGetMemRegionFree(MEMREGION_APPLICATION) >> 10),
           heap_total >> 10, heap_free >> 10,
           (unsigned)(linearSpaceFree() >> 10));
    fflush(stdout);
    fprintf(stderr, "\x1b[4;1H\x1b[2Kimage %u KB, heap free %u KB",
            (unsigned)((__end__ - __start__) >> 10), heap_free >> 10);
}

/* ---- input -------------------------------------------------------------- */

static uint8_t axis(int v, int range)
{
    int a = 128 + v * 127 / range;
    return (uint8_t)(a < 0 ? 0 : a > 255 ? 255 : a);
}

static void read_input(void)
{
    static const struct { u32 key; uint16_t bit; } map[] = {
        { KEY_SELECT, 0x0001 }, { KEY_START, 0x0008 },
        { KEY_DUP, 0x0010 },    { KEY_DRIGHT, 0x0020 },
        { KEY_DDOWN, 0x0040 },  { KEY_DLEFT, 0x0080 },
        { KEY_ZL, 0x0100 },     { KEY_ZR, 0x0200 },
        { KEY_L, 0x0400 },      { KEY_R, 0x0800 },
        { KEY_X, 0x1000 },      { KEY_B, 0x2000 },
        { KEY_A, 0x4000 },      { KEY_Y, 0x8000 },
    };
    circlePosition cp, cs;
    hidScanInput();
    u32 held = hidKeysHeld();
    uint16_t b = 0;
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (held & map[i].key)
            b |= map[i].bit;
    s_buttons = b;
    hidCircleRead(&cp);
    hidCstickRead(&cs);
    s_sticks[0] = axis(cs.dx, 156);
    s_sticks[1] = axis(-cs.dy, 156);
    s_sticks[2] = axis(cp.dx, 156);
    s_sticks[3] = axis(-cp.dy, 156);
    /* a tap on the battle's map moves the cursor; anywhere else it writes a
     * numbered marker to the log, to tie the numbers to a scene */
    touchPosition tp;
    /* a tap's press of CROSS (A): held 4 reads, let go 4 (a game frame can
     * take 3 vsyncs) */
    static int press_t = 8;
    hidTouchRead(&tp);
    int tap = (hidKeysDown() & KEY_TOUCH) ? bottom_touch(tp.px, tp.py) : -1;
    if (s_tap_next < s_ntaps && rt.vsync_count >= s_taps[s_tap_next].v) {
        tap = bottom_touch(s_taps[s_tap_next].x, s_taps[s_tap_next].y);
        printf("tap %d,%d at vsync %u: %d\n", s_taps[s_tap_next].x, s_taps[s_tap_next].y,
               (unsigned)rt.vsync_count, tap);
        s_tap_next++;
        if (tap == 0)
            tap = -1;                   /* (no marker for these) */
    }
    /* the tap's press: 2 CROSS (A), 6 CIRCLE (B); BOTTOM_UP_A and
     * BOTTOM_DOWN_A UP or DOWN, then CROSS (each 4 reads held, 4 not) */
    static uint16_t press_b, press_then;
    if ((tap == 2 || tap == 6 || tap == BOTTOM_UP_A || tap == BOTTOM_DOWN_A) && press_t >= 8) {
        press_t = 0;
        press_b = tap == 6 ? 0x2000 : tap == BOTTOM_UP_A ? 0x0010 : tap == BOTTOM_DOWN_A ? 0x0040 : 0x4000;
        press_then = tap == BOTTOM_UP_A || tap == BOTTOM_DOWN_A ? 0x4000 : 0;
    }
    if (press_t >= 8 && press_then) {
        press_t = 0;
        press_b = press_then;
        press_then = 0;
    }
    if (press_t < 8 && press_t++ < 4)
        s_buttons |= press_b;
    if (tap == 0) {
        static unsigned marks;
        printf("MARK %u at vsync %u (bottom screen tapped)\n", ++marks,
               (unsigned)rt.vsync_count);
        ygo_prof_mark = 1;
        fflush(stdout);
        fprintf(stderr, "\x1b[14;1H\x1b[2Kmark %u logged", marks);
    }
    if ((held & (KEY_START | KEY_SELECT)) == (KEY_START | KEY_SELECT)) {
        printf("user exit (START+SELECT) at vsync %u\n", (unsigned)rt.vsync_count);
        rt.quit = 1;
    }
}

static void pad_read(uint16_t *buttons, uint8_t sticks[4], void *user)
{
    (void)user;
    *buttons = s_buttons;
    memcpy(sticks, s_sticks, 4);
}

/* ---- display ------------------------------------------------------------ */

static void write_ppm(const char *path, const uint8_t *rgba, int w, int h)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; i++)
        fwrite(rgba + (size_t)i * 4, 1, 3, f);
    fclose(f);
    printf("shot: %s\n", path);
}

/* a screenshot due at this present (sdmc:/ygocmc_config.txt "shots=") */
static const char *shot_due(void)
{
    static char path[64];
    if (s_nshots == 0 || s_shot_next >= s_nshots ||
        rt.vsync_count < s_shots[s_shot_next])
        return NULL;
    snprintf(path, sizeof path, "sdmc:/ygocmc_shot_%05u.ppm",
             (unsigned)s_shots[s_shot_next]);
    while (s_shot_next < s_nshots && rt.vsync_count >= s_shots[s_shot_next])
        s_shot_next++;
    return path;
}

/* as GS work, queued with threads=2 (it runs on the main thread in
 * either mode): the GPU composes the circuits onto the top screen; the
 * screenshot path ("" for none) */
static void present_hw(void *data)
{
    int pc = gs_cat_enter(GS_CAT_PRESENT);
    uint64_t t0 = svcGetSystemTick();
    const char *shot = data;
    if (*shot)
        gs_pica_shot(shot);
    gs_pica_present();
    pace_tick();
    gfxFlushBuffers();
    s_t_present += svcGetSystemTick() - t0;
    s_presents++;
    gs_cat_leave(pc);
}

static void present(void)
{
    uint64_t t0 = svcGetSystemTick();
    const char *shot = shot_due();
    if (s_hw) {
        const char *path = shot ? shot : "";
        char buf[64];
        size_t n = strlen(path) + 1;
        if (n > sizeof buf)
            n = sizeof buf;
        memcpy(buf, path, n);
        buf[n - 1] = 0;
        ps2rt_gs_call(present_hw, buf, (uint32_t)n);
        return;
    }
    /* the display sampled at 320x240 directly (gs_display.c) */
    gs_readback_display_scaled(s_rgba, PIC_W, TOP_H);
    uint64_t t1 = svcGetSystemTick();
    s_t_readback += t1 - t0;
    if (shot)
        write_ppm(shot, s_rgba, PIC_W, TOP_H);
    t1 = svcGetSystemTick();
    u8 *fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
    /* columns of 240 pixels, bottom to top, BGR */
    memset(fb, 0, PIC_X * TOP_H * 3);
    memset(fb + (PIC_X + PIC_W) * TOP_H * 3, 0,
           (TOP_W - PIC_X - PIC_W) * TOP_H * 3);
    for (int x = 0; x < PIC_W; x++) {
        u8 *col = fb + (PIC_X + x) * TOP_H * 3;
        const uint8_t *src = s_rgba + (size_t)x * 4;
        for (int y = 0; y < TOP_H; y++) {
            const uint8_t *p = src + (size_t)y * PIC_W * 4;
            u8 *d = col + (TOP_H - 1 - y) * 3;
            d[0] = p[2];
            d[1] = p[1];
            d[2] = p[0];
        }
    }
    gfxFlushBuffers();
    gfxSwapBuffers();
    s_t_present += svcGetSystemTick() - t1;
    s_presents++;
}

/* ---- the once-a-second report ------------------------------------------- */

static void snap(Snap *s)
{
    s->tick = svcGetSystemTick();
    s->vu = rt.prof_vu;
    s->gs = rt.prof_gs;
    s->gs_in_vu = rt.prof_gs_in_vu;
    s->readback = s_t_readback;
    s->present = s_t_present;
    s->snd = rt.prof_snd + s_t_sink;
    s->wait = rt.prof_wait;
    for (int k = 0; k < 4; k++) {
        s->wait_site[k] = rt.prof_wait_site[k];
        s->wait_n[k] = rt.wait_site_n[k];
    }
    s->idle = rt.prof_gs_idle;
    s->vu_q2 = rt.prof_vu_q2;
    s->ee_idle = rt.prof_ee_idle;
    s->gss_idle = rt.prof_gss_idle;
    s->vsync = rt.vsync_count;
    s->steps = rt.frame_steps;
    s->flips = rt.flips;
    s->presents = s_presents;
    s->gpu_wait = 0;
    if (s_hw) {
        GSPicaStats ps;
        gs_pica_stats(&ps);
        s->gpu_wait = ps.wait_ticks;
        s->draws = ps.draws;
        s->pica = ps;
        s->hw = *gs_hw_stats();
    }
    memcpy(s->cat, gs_cat_ticks, sizeof s->cat);
    s->cat_sw = gs_cat_switches;
    memcpy(s->rec, rt.prof_rec, sizeof s->rec);
    memcpy(s->rec_other, rt.prof_rec_other, sizeof s->rec_other);
    memcpy(s->rec_n, rt.prof_rec_n, sizeof s->rec_n);
    memcpy(s->gapb, rt.prof_gapb, sizeof s->gapb);
    memcpy(s->gapb_n, rt.prof_gapb_n, sizeof s->gapb_n);
    memcpy(s->gap_after, rt.prof_gap_after, sizeof s->gap_after);
    s->gap_sig = rt.prof_gap_sig;
    s->vif1 = rt.prof_vif1;
    s->trx = gs_get_stats()->transfers_bytes;
    s->tp_hits = gs_tp_stats.hits;
    s->tp_skips = gs_tp_stats.skips;
    s->tp_hinted = gs_tp_stats.hinted;
    s->tp_learnt = gs_tp_stats.learnt;
    s->tp_lazy = gs_tp_stats.lazy_blocks;
    s->tp_puts = gs_tp_stats.lazy_puts;
    s->tp_bytes = gs_tp_stats.hit_bytes;
    s->tp_misses = gs_tp_stats.misses;
    s->tp_fails = gs_tp_stats.check_fails;
    memcpy(s->io_ticks, rt.io_ticks, sizeof s->io_ticks);
    memcpy(s->io_bytes, rt.io_bytes, sizeof s->io_bytes);
    memcpy(s->io_calls, rt.io_calls, sizeof s->io_calls);
}

/* prof>=1: the disc and memory-card I/O (host time, calls, bytes), when
 * there was any; the whole run's only at the end */
static void report_io(const Snap *a, const Snap *b, const char *what,
                      double wall)
{
    uint32_t dc = b->io_calls[0] - a->io_calls[0];
    uint32_t mc = b->io_calls[1] - a->io_calls[1];
    if (!rt.prof_detail || (!dc && !mc) || (what[0] == 'r' && s_running))
        return;
    printf("  io %s: disc %u calls %llu KB %.1f ms (%.1f%%), memory card "
           "%u calls %llu KB %.1f ms (%.1f%%)\n", what, (unsigned)dc,
           (unsigned long long)((b->io_bytes[0] - a->io_bytes[0]) >> 10),
           (double)(b->io_ticks[0] - a->io_ticks[0]) * 1000.0 / TICKS_PER_SEC,
           (double)(b->io_ticks[0] - a->io_ticks[0]) * 100 / wall, (unsigned)mc,
           (unsigned long long)((b->io_bytes[1] - a->io_bytes[1]) >> 10),
           (double)(b->io_ticks[1] - a->io_ticks[1]) * 1000.0 / TICKS_PER_SEC,
           (double)(b->io_ticks[1] - a->io_ticks[1]) * 100 / wall);
}

/* prof>=1, GPU GS: the texture path of gs_hw.c (GSHwStats): lookups, hits
 * at the same place (of them, by block generations) and by content,
 * misses by why, the bytes compared to confirm content hits, texels
 * converted for the GPU; and its time by part (gs_hw_set_clock), % of
 * wall time. Each lookup is a state build with a texture, not a draw. */
static void report_tex(const Snap *a, const Snap *b, const char *what,
                       double wall)
{
    static const char *const part[GSHW_TT_N] = {
        "lookup", "hash", "compare", "raw", "convert", "create", "copy" };
    const GSHwStats *x = &a->hw, *y = &b->hw;
    uint64_t tot = 0;
    if (!s_hw || !rt.prof_detail || y->tex_lookups == x->tex_lookups)
        return;
    for (int k = 0; k < GSHW_TT_N; k++)
        tot += y->tex_ticks[k] - x->tex_ticks[k];
#define D_(f) ((unsigned long long)(y->f - x->f))
    printf("  tex %s: %llu lookups, hits %llu place (%llu by blocks) %llu "
           "content (%llu by transfer), misses %llu new %llu stale %llu palette; compares %llu "
           "(%llu KB, %llu failed); %llu Ktexels converted (%llu raw), %llu "
           "KB created; %.1f%%:", what, D_(tex_lookups), D_(tex_hit_place),
           D_(tex_hit_block), D_(tex_hit_content), D_(tex_hit_trx), D_(tex_miss_new),
           D_(tex_miss_stale), D_(tex_miss_pal), D_(tex_compares),
           D_(tex_compare_bytes) >> 10, D_(tex_compare_fails),
           D_(tex_texels) >> 10, D_(tex_raw_texels) >> 10,
           D_(tex_bytes) >> 10, (double)tot * 100 / wall);
#undef D_
    for (int k = 0; k < GSHW_TT_N; k++)
        printf(" %s %.1f", part[k],
               (double)(y->tex_ticks[k] - x->tex_ticks[k]) * 100 / wall);
    printf("\n");
}

/* prof=2, GPU GS: the PICA back end's callbacks (gs_pica.c), % of wall
 * time and calls; the GS stage's rest is the front end */
static void report_pica(const Snap *a, const Snap *b, const char *what,
                        double wall)
{
    static const char *const name[GSPICA_NCB] = {
        "targets", "draw", "textures", "download", "upload", "present",
        "batch", "batch_done" };
    if (!s_hw || !(b->pica.cb_calls[5] - a->pica.cb_calls[5]) &&
        !(b->pica.cb_calls[7] - a->pica.cb_calls[7]))
        return;     /* not timed (prof=2) or nothing presented */
    printf("  pica %s: frames ended early %u;", what,
           (unsigned)(b->pica.splits - a->pica.splits));
    for (int k = 0; k < GSPICA_NCB; k++)
        printf(" %s %.1f%% (%u)", name[k],
               (double)(b->pica.cb_ticks[k] - a->pica.cb_ticks[k]) * 100 /
                   wall,
               (unsigned)(b->pica.cb_calls[k] - a->pica.cb_calls[k]));
    printf("\n");
}

/* prof>=1: the thread that runs the GS stage (the GS thread with
 * gsthread=1, else the main thread's waits), its time by part (gs_cat_*,
 * gs/gs.h), % of wall time: GIF parsing and register writes, uploads
 * into the VRAM model, the batched vertex path, clipping, state builds and
 * applies, textures, citro3d draws and frame submission, waits for the
 * GPU, the present, render-target readbacks; "other" is the rest of the
 * thread's busy time (q2 records, platform calls), "idle" its sleep; the
 * clock switches made (each costs a tick read, a system call: "clock"
 * is their estimated share of the wall time, from s_tick_cost) */
static double s_tick_cost;             /* ticks a svcGetSystemTick takes */
static void report_gst(const Snap *a, const Snap *b, const char *what,
                       double wall)
{
    static const char *const name[GS_CAT_N] = {
        "other", "gif", "upload", "vertex", "clip", "state", "tex", "draw",
        "gpuwait", "present", "readback" };
    if (!rt.prof_detail || !gs_prof_clock)
        return;
    double d[GS_CAT_N], idle = 0.0;
    for (int k = 0; k < GS_CAT_N; k++)
        d[k] = (double)(b->cat[k] - a->cat[k]);
    if (rt.gs_stage_thread) {
        /* the GS thread sleeps in OTHER */
        idle = (double)(b->gss_idle - a->gss_idle);
        d[GS_CAT_OTHER] -= idle;
        if (d[GS_CAT_OTHER] < 0.0)
            d[GS_CAT_OTHER] = 0.0;
    }
    printf("  gst %s:", what);
    for (int k = 1; k < GS_CAT_N; k++)
        printf(" %s %.1f", name[k], d[k] * 100 / wall);
    if (rt.gs_stage_thread)
        printf(" other %.1f idle %.1f", d[GS_CAT_OTHER] * 100 / wall, idle * 100 / wall);
    printf(" (%%; %llu switches, clock ~%.1f)\n", (unsigned long long)(b->cat_sw - a->cat_sw),
           (double)(b->cat_sw - a->cat_sw) * s_tick_cost * 100 / wall);
    if (rt.gs_stage_thread) {
        /* the GS thread by q2 record (gsvu.c's R_*): its time, of that
         * outside the parts above, and the records; the rest of OTHER is
         * between records */
        static const char *const rn[16] = { "pad", "unpack", "mpgmap", "mpgcopy", "gif",
            "priv", "vsync", "vu1", "call", "quit", "kick", "hle", "unpq", "vifraw",
            "tkhint", "gifref" };
        uint64_t in_rec = 0, oth = 0;
        printf("  gsrec %s:", what);
        for (int k = 0; k < 16; k++) {
            uint32_t n = b->rec_n[k] - a->rec_n[k];
            if (!n)
                continue;
            double t = (double)(b->rec[k] - a->rec[k]), o = (double)(b->rec_other[k] - a->rec_other[k]);
            in_rec += b->rec[k] - a->rec[k];
            oth += b->rec_other[k] - a->rec_other[k];
            printf(" %s %.1f (other %.1f, %u)", rn[k], t * 100 / wall, o * 100 / wall, (unsigned)n);
        }
        double between = d[GS_CAT_OTHER] - (double)oth;
        printf("; in records %.1f, other between records %.1f (%%)\n",
               (double)in_rec * 100 / wall, between * 100 / wall);
        /* the gaps between records by size, by the record before them,
         * and the part spent on the wake-up signals after a record */
        static const char *const gn[4] = { "<2us", "2-10us", "10-100us", "100us+" };
        printf("  gsgap %s:", what);
        for (int k = 0; k < 4; k++)
            printf(" %s %.1f (%u)", gn[k], (double)(b->gapb[k] - a->gapb[k]) * 100 / wall,
                   (unsigned)(b->gapb_n[k] - a->gapb_n[k]));
        printf("; after");
        for (int k = 0; k < 16; k++)
            if (b->gap_after[k] != a->gap_after[k])
                printf(" %s %.1f", rn[k], (double)(b->gap_after[k] - a->gap_after[k]) * 100 / wall);
        printf("; signals %.1f (%%)\n", (double)(b->gap_sig - a->gap_sig) * 100 / wall);
    }
    /* the once-a-second line: the parts' single stretches of 10 ms or
     * more (gs_cat_long_*; OTHER, where the thread sleeps, left out),
     * then counted afresh (read and cleared while the GS thread runs: a
     * stretch may land in the next second) */
    if (what[0] != 'l')
        return;
    int any = 0;
    for (int k = 1; k < GS_CAT_N; k++) {
        uint32_t n = gs_cat_long_n[k];
        if (!n)
            continue;
        const char *where = gs_cat_long_where[k];
        printf("%s %s %u (max %.1f ms%s%s)", any ? "," : "  gst long stretches:", name[k],
               (unsigned)n, (double)gs_cat_long_max[k] * 1000.0 / (double)TICKS_PER_SEC,
               where ? ", at " : "", where ? where : "");
        any = 1;
        gs_cat_long_n[k] = 0;
        gs_cat_long_max[k] = 0;
        gs_cat_long_where[k] = NULL;
    }
    if (any)
        printf("\n");
    gs_cat_long_n[GS_CAT_OTHER] = 0;
    gs_cat_long_max[GS_CAT_OTHER] = 0;
}

/* the split of a stretch of wall time a..b, to the log and (row) bottom */
/* GPU time (real hardware: Azahar reports its own host timing here, so
 * read these numbers on a console only): per GPU frame, the GPU's busy
 * time (avg, max: gs_pica.c, its GX queue not empty) and the CPU time
 * citro3d saw between frame begin and end; "GPU busy" is the busy time
 * over wall time; "kicks" are pieces of frames sent before their end */
/* "abtest=N": every N seconds the next of 8 settings, to compare them in
 * one run on the console: bit 0 kept models drawn from the GPU's copy,
 * bit 1 kicks every 32 draws (else 12), bit 2 the one-strip chains and
 * lit models with their normals as sent (else as microcode); the gpu time
 * line says which was on in its second ("ab N"; a second right after a
 * change has both) */
static int s_abtest, s_ab_sec, s_ab_var = 7;
static void ab_apply(int v)
{
    s_ab_var = v;
    gs_pica_set_pool(v & 1);
    gs_pica_set_kick(v & 2 ? 32 : 12);
    vu_hle_one = (v >> 2) & 1;
    vu_hle_exact = !(v & 4);
}

static void report_gpu(const Snap *a, const Snap *b, const char *what,
                       double wall)
{
    if (!s_hw)
        return;
    if (s_abtest > 0 && what[0] == 'l') {
        printf("  ab %d\n", s_ab_var);
        if (++s_ab_sec % s_abtest == 0)
            ab_apply((s_ab_var + 1) & 7);
    }
    uint64_t n = b->pica.gpu_timed - a->pica.gpu_timed;
    if (!n)
        return;
    double draw = (double)(b->pica.gpu_draw_us - a->pica.gpu_draw_us);
    double cpu = (double)(b->pica.gpu_cpu_us - a->pica.gpu_cpu_us);
    double wall_us = wall * 1e6 / (double)TICKS_PER_SEC;
    /* the max is reset after every once-a-second report */
    double mx = what[0] == 'l' ? b->pica.gpu_draw_max_us / 1000.0 : 0.0;
    printf("  gpu time %s: %llu frames, draw avg %.2f ms max %.2f ms, "
           "cpu-in-frame avg %.2f ms, GPU busy %.1f%%, splits %llu, kicks %llu, "
           "mipmapped textures %llu (without for want of memory %llu; draws 3D %llu, 2D %llu), clipped %llu (dropped %llu, no room %llu)\n", what,
           (unsigned long long)n, draw / n / 1000.0, mx, cpu / n / 1000.0,
           draw * 100.0 / wall_us,
           (unsigned long long)(b->pica.splits - a->pica.splits),
           (unsigned long long)(b->pica.kicks - a->pica.kicks),
           (unsigned long long)(b->pica.mip_texs - a->pica.mip_texs),
           (unsigned long long)(b->pica.mip_short - a->pica.mip_short),
           (unsigned long long)(b->pica.mip_draws_3d - a->pica.mip_draws_3d),
           (unsigned long long)(b->pica.mip_draws_2d - a->pica.mip_draws_2d),
           (unsigned long long)(b->pica.clip_tris - a->pica.clip_tris),
           (unsigned long long)(b->pica.clip_dropped - a->pica.clip_dropped),
           (unsigned long long)(b->pica.clip_overflow - a->pica.clip_overflow));
    if (b->trx != a->trx)
        printf("  gs transfers %s: %llu KB; prepared %llu (%llu KB copied, %llu already "
               "in place; %llu hashed by the VU thread), not prepared %llu; learnt %llu (%llu KB "
               "kept), %llu KB put off, %llu KB of it copied after all%s\n", what,
               (unsigned long long)((b->trx - a->trx) >> 10),
               (unsigned long long)(b->tp_hits - a->tp_hits),
               (unsigned long long)((b->tp_bytes - a->tp_bytes) >> 10),
               (unsigned long long)(b->tp_skips - a->tp_skips),
               (unsigned long long)(b->tp_hinted - a->tp_hinted),
               (unsigned long long)(b->tp_misses - a->tp_misses),
               (unsigned long long)(b->tp_learnt - a->tp_learnt),
               (unsigned long long)(gs_tp_stats.learnt_bytes >> 10),
               (unsigned long long)((b->tp_lazy - a->tp_lazy) >> 2),
               (unsigned long long)((b->tp_puts - a->tp_puts) >> 2),
               b->tp_fails != a->tp_fails ? ", CHECK FAILED" : "");
    if (what[0] == 'l') {
        /* 256 KB or more in the second written by pixels, by format */
        static u64 px[64], ll;
        int any = 0;
        for (int i = 0; i < 64; i++) {
            u64 d = gs_tp_stats.px_bytes[i] - px[i];
            px[i] = gs_tp_stats.px_bytes[i];
            if (d >= 256u << 10)
                printf("%s psm %02x %llu KB", any++ ? "," : "  by pixels last s:", i,
                       (unsigned long long)(d >> 10));
        }
        if (gs_tp_stats.ll_bytes - ll >= 64u << 10)
            printf("%s local to local %llu KB", any++ ? "," : "  by pixels last s:",
                   (unsigned long long)((gs_tp_stats.ll_bytes - ll) >> 10));
        ll = gs_tp_stats.ll_bytes;
        if (any)
            printf("\n");
        /* transfers written by pixels and not learnt (gs_texpack.c,
         * lt_refuse): seen once, shape, too big, budget in use, psm, memory */
        static uint64_t rp[6];
        const uint64_t *r = gs_tp_stats.refused;
        if (r[1] != rp[1] || r[2] != rp[2] || r[3] != rp[3] || r[5] != rp[5])
            printf("  not learnt last s: once %llu, shape %llu, big %llu, budget %llu, memory %llu; "
                   "last big one psm %u bw %u %ux%u (why %u)\n",
                   (unsigned long long)(r[0] - rp[0]), (unsigned long long)(r[1] - rp[1]),
                   (unsigned long long)(r[2] - rp[2]), (unsigned long long)(r[3] - rp[3]),
                   (unsigned long long)(r[5] - rp[5]), (unsigned)gs_tp_stats.ref_psm,
                   (unsigned)gs_tp_stats.ref_bw, (unsigned)gs_tp_stats.ref_w,
                   (unsigned)gs_tp_stats.ref_h, (unsigned)gs_tp_stats.ref_why);
        memcpy(rp, r, sizeof rp);
    }
    if (b->pica.hle_batches + b->pica.hle_fallback != a->pica.hle_batches + a->pica.hle_fallback)
        printf("  vu hle %s: %llu batches (%llu vertices, %llu uniform sets), %llu as packets; %llu leaving the target (%llu wholly; %llu triangles clipped, %llu dropped)\n", what,
               (unsigned long long)(b->pica.hle_batches - a->pica.hle_batches),
               (unsigned long long)(b->pica.hle_verts - a->pica.hle_verts),
               (unsigned long long)(b->pica.hle_unif - a->pica.hle_unif),
               (unsigned long long)(b->pica.hle_fallback - a->pica.hle_fallback),
               (unsigned long long)(b->pica.hle_outside - a->pica.hle_outside),
               (unsigned long long)(b->pica.hle_culled - a->pica.hle_culled),
               (unsigned long long)(b->pica.hle_tclip - a->pica.hle_tclip),
               (unsigned long long)(b->pica.hle_tdrop - a->pica.hle_tdrop));
    static uint32_t dry, added;
    if (s_snd_dry != dry || s_snd_added != added) {
        printf("  sound: fields that found the DSP without sound %lu, frames added %lu, since the last such line\n",
               (unsigned long)(s_snd_dry - dry), (unsigned long)(s_snd_added - added));
        dry = s_snd_dry;
        added = s_snd_added;
    }
    static uint32_t locals;
    if (vu_hle_stats.local != locals) {
        printf("  batches with local lights: %lu since the last such line\n",
               (unsigned long)(vu_hle_stats.local - locals));
        locals = vu_hle_stats.local;
    }
    if (b->hw.tex_short != a->hw.tex_short || b->hw.tex_none != a->hw.tex_none)
        printf("  out of memory for textures %s: %lu things let go, %lu drawn without theirs\n",
               what, (unsigned long)(b->hw.tex_short - a->hw.tex_short),
               (unsigned long)(b->hw.tex_none - a->hw.tex_none));
    if (b->pica.pool_models)
        printf("  model vertices with the GPU so far: %lu models, %lu vertices now, begun anew %lu times\n",
               (unsigned long)b->pica.pool_models, (unsigned long)b->pica.pool_verts,
               (unsigned long)b->pica.pool_resets);
}

static void report(const Snap *a, const Snap *b, const char *what, int row)
{
    double wall = (double)(b->tick - a->tick);
    if (wall <= 0)
        return;
    double sec = wall / (double)TICKS_PER_SEC;
    double gs_in_vu = (double)(b->gs_in_vu - a->gs_in_vu);
    double vu = (double)(b->vu - a->vu) - gs_in_vu;
    double gs = (double)(b->gs - a->gs);
    double rb = (double)(b->readback - a->readback);
    double pr = (double)(b->present - a->present);
    double snd = (double)(b->snd - a->snd);
    double ee = wall - vu - gs - rb - pr - snd;
    double vps = (double)(b->vsync - a->vsync) / sec;
    if (rt.gs_thread) {
        /* two cores: the main thread (EE code and runtime, sound, and
         * in its waits the GS stage -- GIF, GS front end, citro3d, present
         * -- or idle) and the VU thread (VU1, the VIF1 parser and the
         * rest, idle). GS: the GS stage less the present */
        double wait = (double)(b->wait - a->wait);
        double ee_idle = (double)(b->ee_idle - a->ee_idle);
        double busy = wall - (double)(b->idle - a->idle);
        double stage = wait - ee_idle;
        ee = wall - wait - snd;
        if (rt.gs_stage_thread) {
            /* three threads: the main thread (EE code and runtime, sound,
             * waits: spinning or asleep), the VU thread, the GS thread
             * (the GS stage: with prof>=1 split into GS work -- GIF, GS
             * model, front end, citro3d -- and the present; idle) */
            double gbusy = wall - (double)(b->gss_idle - a->gss_idle);
            if (!rt.prof_detail)
                gs = gbusy - pr;
            printf("speed %s: %.2f s wall, vsyncs %u (%.2f/s, %.1f%% of 59.94), "
                   "frame steps %u, flips %u, presents %u; main thread: EE+runtime "
                   "%.1f%% sound %.1f%% wait %.1f%% (asleep %.1f%%); VU thread "
                   "(core %d): VU %.1f%% VIF+other %.1f%% idle %.1f%%; GS thread "
                   "(core %d): GS %.1f%% present %.1f%% other %.1f%% idle %.1f%%\n",
                   what, sec, (unsigned)(b->vsync - a->vsync), vps,
                   vps * 100.0 / 59.94, (unsigned)(b->steps - a->steps),
                   (unsigned)(b->flips - a->flips), b->presents - a->presents,
                   ee * 100 / wall, snd * 100 / wall, wait * 100 / wall,
                   ee_idle * 100 / wall, s_gs_core, vu * 100 / wall,
                   (busy - vu) * 100 / wall, (wall - busy) * 100 / wall,
                   s_gss_core, gs * 100 / wall, pr * 100 / wall,
                   (gbusy - gs - pr) * 100 / wall, (wall - gbusy) * 100 / wall);
            {
                /* the main thread's waits by where (the rest: room in
                 * the queue), % of wall time and how many */
                static const char *const wn[4] = { "kick end", "CSR/SIGLBLID read",
                                                   "VU1 memory", "everything" };
                double ws = 0;
                if (what[0] == 'l') {
                    pace_report();
                    printf("  three fields a frame so far: %u fields, %u times; now %s\n",
                           s_step_fields3, s_step_turns,
                           rt.step_fields >= 3 ? "on" : "off");
                    ygo_pmu_report(sec, (unsigned)(b->vsync - a->vsync));
                }
                printf("  vif cache so far: hits %u learnt %u changed %u stale %u flushes %u\n",
                       (unsigned)rt.vc_hits, (unsigned)rt.vc_learnt, (unsigned)rt.vc_changed,
                       (unsigned)rt.vc_stale, (unsigned)rt.vc_flushes);
                printf("  model batches without their program so far: %u (templates %u)\n",
                       (unsigned)rt.vt_models, (unsigned)rt.vt_tmpls);
                printf("  ee waits %s:", what);
                for (int k = 0; k < 4; k++) {
                    double d = (double)(b->wait_site[k] - a->wait_site[k]);
                    ws += d;
                    printf(" %s %.1f%% (%u)", wn[k], d * 100 / wall,
                           (unsigned)(b->wait_n[k] - a->wait_n[k]));
                }
                printf(" queue room %.1f%%; VU thread waits for GS queue room "
                       "%.1f%%; VIF1 DMA (of EE+runtime) %.1f%%; "
                       "interrupts not as foreseen (so far) %u\n",
                       (wait - ws) * 100 / wall,
                       (double)(b->vu_q2 - a->vu_q2) * 100 / wall,
                       (double)(b->vif1 - a->vif1) * 100 / wall,
                       (unsigned)rt.vu_sig_late);
                if (what[0] == 'l') {   /* the once-a-second line */
                    static u32 evp[4];
                    printf("  event waits last s: main %u, VU %u, GS %u, sound %u\n",
                           (unsigned)(s_ev_n[0] - evp[0]), (unsigned)(s_ev_n[1] - evp[1]),
                           (unsigned)(s_ev_n[2] - evp[2]), (unsigned)(s_ev_n[3] - evp[3]));
                    for (int k = 0; k < 4; k++)
                        evp[k] = s_ev_n[k];
                    /* signals by the signalling thread: number, time, the longest */
                    static u32 sgp[4];
                    static u64 stp[4];
                    static const char *const tn[4] = { "main", "VU", "GS", "sound" };
                    printf("  event signals last s:");
                    for (int k = 0; k < 4; k++) {
                        printf(" %s %u (%.1f%%, max %.2f ms)", tn[k], (unsigned)(s_sig_n[k] - sgp[k]),
                               (double)(s_sig_t[k] - stp[k]) * 100 / wall,
                               (double)s_sig_max[k] * 1000 / (double)TICKS_PER_SEC);
                        sgp[k] = s_sig_n[k];
                        stp[k] = s_sig_t[k];
                        s_sig_max[k] = 0;
                    }
                    printf("%s; on cores: main %d VU %d GS %d sound %d\n",
                           s_ev_poll_us ? " (evpoll: not timed)" : "",
                           (int)s_th_cpu[0], (int)s_th_cpu[1], (int)s_th_cpu[2], (int)s_th_cpu[3]);
                }
            }
            printf("  gpu %s: %u draw calls\n", what,
                   (unsigned)(b->draws - a->draws));
            report_gpu(a, b, what, wall);
            report_pica(a, b, what, wall);
            report_gst(a, b, what, wall);
            report_tex(a, b, what, wall);
            report_io(a, b, what, wall);
            fflush(stdout);
            fprintf(stderr, "\x1b[%d;1H\x1b[2K%s %.2f vsync/s (%.1f%%)", row,
                    what, vps, vps * 100.0 / 59.94);
            fprintf(stderr, "\x1b[%d;1H\x1b[2K EE %2.0f W %2.0f | VU %2.0f I "
                    "%2.0f | GS %2.0f I %2.0f %%", row + 1, ee * 100 / wall,
                    wait * 100 / wall, vu * 100 / wall,
                    (wall - busy) * 100 / wall, gbusy * 100 / wall,
                    (wall - gbusy) * 100 / wall);
            return;
        }
        if (!rt.prof_detail)
            gs = stage - pr;
        printf("speed %s: %.2f s wall, vsyncs %u (%.2f/s, %.1f%% of 59.94), "
               "frame steps %u, flips %u, presents %u; main thread: EE+runtime "
               "%.1f%% sound %.1f%% GS %.1f%% present %.1f%% other wait "
               "%.1f%% idle %.1f%%; VU thread (core %d): VU %.1f%% VIF+other "
               "%.1f%% idle %.1f%%\n", what,
               sec, (unsigned)(b->vsync - a->vsync), vps, vps * 100.0 / 59.94,
               (unsigned)(b->steps - a->steps), (unsigned)(b->flips - a->flips),
               b->presents - a->presents, ee * 100 / wall, snd * 100 / wall,
               gs * 100 / wall, pr * 100 / wall,
               (stage - gs - pr) * 100 / wall, ee_idle * 100 / wall,
               s_gs_core, vu * 100 / wall, (busy - vu) * 100 / wall,
               (wall - busy) * 100 / wall);
        printf("  gpu %s: %u draw calls\n", what,
               (unsigned)(b->draws - a->draws));
        report_gpu(a, b, what, wall);
        report_pica(a, b, what, wall);
        report_gst(a, b, what, wall);
        report_tex(a, b, what, wall);
        report_io(a, b, what, wall);
        fflush(stdout);
        fprintf(stderr, "\x1b[%d;1H\x1b[2K%s %.2f vsync/s (%.1f%%)", row,
                what, vps, vps * 100.0 / 59.94);
        fprintf(stderr, "\x1b[%d;1H\x1b[2K EE %2.0f GS %2.0f I %2.0f | VU "
                "%2.0f I %2.0f %%", row + 1, ee * 100 / wall,
                stage * 100 / wall, ee_idle * 100 / wall, vu * 100 / wall,
                (wall - busy) * 100 / wall);
        return;
    }
    printf("speed %s: %.2f s wall, vsyncs %u (%.2f/s, %.1f%% of 59.94), "
           "frame steps %u, flips %u, presents %u; time EE+runtime %.1f%% "
           "VU %.1f%% GS %.1f%% readback %.1f%% present %.1f%% sound %.1f%%\n",
           what,
           sec, (unsigned)(b->vsync - a->vsync), vps, vps * 100.0 / 59.94,
           (unsigned)(b->steps - a->steps), (unsigned)(b->flips - a->flips),
           b->presents - a->presents, ee * 100 / wall, vu * 100 / wall,
           gs * 100 / wall, rb * 100 / wall, pr * 100 / wall,
           snd * 100 / wall);
    if (s_hw)
        printf("  gpu %s: %u draw calls, GPU wait %.1f%% (in GS/present)\n", what,
               (unsigned)(b->draws - a->draws),
               (double)(b->gpu_wait - a->gpu_wait) * 100 / wall);
    report_gpu(a, b, what, wall);
    report_pica(a, b, what, wall);
    report_gst(a, b, what, wall);
    report_tex(a, b, what, wall);
    report_io(a, b, what, wall);
    fflush(stdout);
    fprintf(stderr, "\x1b[%d;1H\x1b[2K%s %.2f vsync/s (%.1f%%)", row, what,
            vps, vps * 100.0 / 59.94);
    fprintf(stderr, "\x1b[%d;1H\x1b[2K EE %2.0f VU %2.0f GS %2.0f RB %2.0f "
            "PR %2.0f SND %2.0f %%", row + 1, ee * 100 / wall,
            vu * 100 / wall, gs * 100 / wall, rb * 100 / wall,
            pr * 100 / wall, snd * 100 / wall);
}

/* ---- the stall watchdog ----------------------------------------------- */

/* A thread above the main thread on its core wakes every 250 ms. When no
 * vsync has come for 1.5 s (outside aptMainLoop) it has ps2rt sample the
 * EE for one period (ps2rt_sample_begin/end: every recompiled function
 * entry counted) and logs "stall:" lines -- the EE's progress (cycles,
 * syscalls, function entries), its pc/ra/sp, the most entered functions
 * and the stack -- then again every 4 s while the stall lasts (5 at most
 * per stall, 40 per run), and "stall: over" at the next vsync. Nothing
 * runs on the main thread unless a stall is being sampled. */
#define WD_PERIOD_NS (250 * 1000 * 1000LL)
static volatile u64 s_wd_tick;          /* svcGetSystemTick at the last vsync */
static volatile u32 s_wd_vsync;
static volatile int s_wd_apt, s_wd_quit;
static Thread s_wd_th;

static void watchdog(void *arg)
{
    (void)arg;
    u32 stall_v = ~0u;                  /* the vsync a stall began after */
    u64 stall_t = 0, last = 0;
    unsigned n_stall = 0, n_run = 0;
    int sampling = 0;
    while (!s_wd_quit) {
        svcSleepThread(WD_PERIOD_NS);
        u64 now = svcGetSystemTick(), t = s_wd_tick;
        u32 v = s_wd_vsync;
        if (sampling) {
            sampling = 0;
            ps2rt_sample_end("no vsync", (unsigned)((now - t) * 1000 /
                                                    TICKS_PER_SEC),
                             n_stall == 1);
        }
        if (stall_v != ~0u && v != stall_v) {
            printf("stall: over at vsync %u, %u ms without a vsync\n",
                   (unsigned)v, (unsigned)((t - stall_t) * 1000 /
                                           TICKS_PER_SEC));
            stall_v = ~0u;
        }
        if (!t || s_wd_apt || now - t < TICKS_PER_SEC * 3 / 2)
            continue;
        if (stall_v != v) {
            stall_v = v;
            stall_t = t;
            n_stall = 0;
        } else if (now - last < TICKS_PER_SEC * 4) {
            continue;
        }
        if (n_stall >= 5 || n_run >= 40)
            continue;
        n_stall++;
        n_run++;
        last = now;
        {   /* where the other threads are */
            static const char *const tn[4] = { "main", "VU", "GS", "sound" };
            static u32 n_prev[4], gsw_prev;
            const void *sev = NULL;
            char b[256];
            rt_sound_diag(b, sizeof b, &sev);
            printf("stall: %s\n", b);
            for (int k = 0; k < 4; k++) {
                const void *w = s_ev_at[k];
                const char *nm = w == sev && w ? "snd_ev (sound thread: for the vblank)"
                                              : rt_gsvu_ev_name(w);
                printf("stall: %s thread: %s%s%s, %u waits since the last report\n",
                       tn[k], w ? "waiting for " : "not in an event wait",
                       w ? (nm ? nm : "an unknown event") : "", "",
                       (unsigned)(s_ev_n[k] - n_prev[k]));
                n_prev[k] = s_ev_n[k];
            }
            u64 gsw = gs_cat_switches;
            printf("stall: GS thread part %d (where %s), %llu part switches since\n",
                   gs_cat_now(), gs_cat_where ? gs_cat_where : "-",
                   (unsigned long long)(gsw - gsw_prev));
            gsw_prev = (u32)gsw;
            rt_gsvu_diag(b, sizeof b);
            printf("stall: %s\n", b);
        }
        ps2rt_sample_begin();
        sampling = 1;
    }
    if (sampling)
        ps2rt_sample_end("no vsync (at exit)", 0, 0);
}

static void watchdog_start(void)
{
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    s_wd_th = threadCreate(watchdog, NULL, 16 * 1024,
                           prio > 0x18 ? prio - 1 : prio, 0, false);
    if (!s_wd_th)
        printf("stall watchdog: no thread\n");
}

static void watchdog_stop(void)
{
    if (!s_wd_th)
        return;
    s_wd_quit = 1;
    threadJoin(s_wd_th, U64_MAX);
    threadFree(s_wd_th);
    s_wd_th = NULL;
}

/* ---- each vblank ------------------------------------------------------- */

/* "vunative_from=V": the native VU modules from vsync V on (a before/after
 * measurement in one run; with vunative=0 before it) */
static uint32_t s_native_from;

/* "pace=0": the game runs as fast as it can (benches). Otherwise a vsync
 * takes at least 1/59.94 s: run 28's menus ran at 200 %, which dropped
 * half of the sound and doubled what a button press does. A vsync that
 * was late is made up for by the next ones, up to PACE_DEBT of them (the
 * sound has SND_BUFS fields queued to bridge it). */
#define PACE_DEBT 3
static int s_pace_on = 1;
/* "ahead=N": the EE at most N vsyncs ahead of the GS stage (0: no limit) */
static uint32_t s_ahead = 4;

/*
 * "step=auto" (default): two fields a game frame, as the game has it, while
 * the console keeps up, three where it does not. The game moves by the time
 * it measures, so with three it runs at its full speed with 20 pictures a
 * second and a third less work a second, instead of slowing down
 * (docs/ygo/perf.md, "Three fields a frame"). "step=0": always the game's
 * two; "step=N": always at least N.
 *
 * To three: STEP_LATE fields behind. Back to two: when each thread was idle
 * STEP_IDLE of the time, so that its work fits into two fields again (half
 * as much again a second), for a number of windows of STEP_WIN fields in a
 * row. A return that fails within STEP_GOOD fields doubles that number (to
 * STEP_TRIES_MAX), one that lasts sets it back to one. With the VU and the
 * GS thread idle STEP_QUIET of the time one window is enough: that is a
 * loading screen, which loads so much a game frame, and which is late for
 * the disc and not for its work.
 */
#define STEP_LATE    1.5f
#define STEP_IDLE    0.40f
#define STEP_QUIET   0.60f
#define STEP_WIN     30u
#define STEP_GOOD    600u
#define STEP_TRIES_MAX 16u
static int s_step_auto = 1;
static uint64_t s_pace_slept;               /* ticks pace_wait slept */

static void step_auto(float late)
{
    static uint32_t tries = 1, good, n;     /* n: fields in this state/window */
    static uint64_t t0, main0, vu0, gs0;
    uint64_t now = svcGetSystemTick(), vu = rt.prof_gs_idle, gs = rt.prof_gss_idle;
    n++;
    if (rt.step_fields < 3) {
        if (n == STEP_GOOD)
            tries = 1;
        if (late <= STEP_LATE)
            return;
        if (n < STEP_GOOD && s_step_turns)
            tries = tries * 2 > STEP_TRIES_MAX ? STEP_TRIES_MAX : tries * 2;
        rt.step_fields = 3;
        s_step_turns++;
        good = 0;
    } else {
        s_step_fields3++;
        if (n < STEP_WIN)
            return;
        float wall = (float)(now - t0);
        float m = (float)(s_pace_slept - main0) / wall;
        float v = rt.gs_thread ? (float)(vu - vu0) / wall : 1.0f;
        float g = rt.gs_stage_thread ? (float)(gs - gs0) / wall : 1.0f;
        good = late < 0.5f && m >= STEP_IDLE && v >= STEP_IDLE && g >= STEP_IDLE ?
               good + 1 : 0;
        if (good >= tries || (good && rt.gs_stage_thread && v >= STEP_QUIET && g >= STEP_QUIET))
            rt.step_fields = 0;
    }
    n = 0;
    t0 = now;
    main0 = s_pace_slept;
    vu0 = vu;
    gs0 = gs;
}

static void pace_wait(void)
{
    static uint64_t next;
    const uint64_t field = (uint64_t)(SYSCLOCK_ARM11 / 59.94);
    uint64_t now = svcGetSystemTick(), step = field;
    if (s_snd_on) {
        /* the DSP's clock is not the CPU's: 1 % slower with the queue
         * full, so that no field is dropped */
        if (snd_queued() >= 2400)
            step += field / 100;
    }
    next += step;
    if (s_step_auto)
        step_auto((float)(int64_t)(now - next) / (float)field);
    if (now >= next + PACE_DEBT * field) {
        next = now - PACE_DEBT * field;
        return;
    }
    if (now < next) {
        svcSleepThread((s64)((next - now) * 1000000000ull / SYSCLOCK_ARM11));
        s_pace_slept += svcGetSystemTick() - now;
    }
}

/* "profscene=N": profmark's recording starts N vsyncs after the attack
 * scene of an input script's "attack" (ps2rt/pad.c) */
static int s_prof_scene;        /* (from 1: 0 is off) */

static void on_frame(uint32_t vsync, void *user)
{
    (void)user;
    if (s_prof_scene && rt.scene_vsync &&
        vsync >= rt.scene_vsync + (unsigned)s_prof_scene) {
        s_prof_scene = 0;
        ygo_prof_mark = 1;
    }
    if (s_ahead)
        ps2rt_gs_ahead(s_ahead);
    if (s_pace_on)
        pace_wait();
    if (s_native_from && vsync >= s_native_from && !vu_native_mode) {
        vu_native_mode = 1;
        printf("vunative: on at vsync %u\n", (unsigned)vsync);
    }
    s_wd_vsync = vsync;
    s_wd_tick = svcGetSystemTick();
    read_input();
    /* aptMainLoop runs APT hooks on this thread (citro3d's saves the GPU
     * state on HOME or sleep): the GS work queued so far is done first
     * when APT has something to do. Not every vblank: the EE no longer
     * waits for the GS stage there (the GS registers it reads come from
     * the VU thread), and the GS stage may run behind the EE. With
     * gsthread=0 the GS stage runs on this thread only, so nothing of it
     * runs while APT has the application suspended either way; on its own
     * thread, apt_hook makes sure of it (a suspend that comes after this
     * check). */
    if (aptShouldJumpToHome() || aptShouldClose() || !aptIsActive())
        ps2rt_gs_sync();
    uint64_t t_apt = svcGetSystemTick();
    s_wd_apt = 1;
    int apt_ok = aptMainLoop();
    s_wd_apt = 0;
    s_wd_tick = svcGetSystemTick();
    if (!apt_ok) {
        printf("APT: exit requested at vsync %u\n", (unsigned)vsync);
        rt.quit = 1;
        return;
    }
    /* the application suspended (HOME, sleep, a system applet): that
     * time shows as EE+runtime in the speed line */
    t_apt = svcGetSystemTick() - t_apt;
    if (t_apt >= TICKS_PER_SEC / 10)
        printf("APT: suspended %u ms at vsync %u\n",
               (unsigned)(t_apt * 1000 / TICKS_PER_SEC), (unsigned)vsync);
    /* a new picture: once per game frame (the game flips every field and
     * steps every other one), or every 60 fields when nothing flips */
    if ((rt.flips != s_last_flips && rt.frame_steps != s_last_steps) ||
        vsync - s_last_present_vsync >= 60) {
        s_last_flips = rt.flips;
        s_last_steps = rt.frame_steps;
        s_last_present_vsync = vsync;
        /* "frameskip=1": every second picture, its VU1 work skipped */
        if (ps2rt_frame_shown()) {
            bottom_frame();
            present();
        }
    }
    uint64_t now = svcGetSystemTick();
    if (now - s_prev.tick >= TICKS_PER_SEC) {
        Snap cur;
        snap(&cur);
        report(&s_prev, &cur, "last s", 7);
        /* the run's own totals every tenth time: with them each second the
         * log passed 2 MB in 8 minutes (run 25), and the file's growth to
         * 3 MB held up the game's disc reads for 11 s */
        static unsigned nrep;
        if (++nrep % 10 == 0)
            report(&s_first, &cur, "run", 10);
        if (s_hw)
            gs_pica_stats_reset_max();
        fprintf(stderr, "\x1b[13;1H\x1b[2Kvsync %u  steps %u  flips %u",
                (unsigned)cur.vsync, (unsigned)cur.steps, (unsigned)cur.flips);
        s_prev = cur;
    }
}

/* rt_fatal() and the like end in exit(): keep the message on screen */
static void at_exit(void)
{
    if (!s_running)
        return;
    s_running = 0;
    s_wd_apt = 1;                       /* waiting for START is no stall */
    ygo_log_sync();
    bottom_console();
    fprintf(stderr, "\x1b[16;1H\x1b[31mThe game stopped (fatal error).\n"
            "See sdmc:/ygocmc_log.txt.\nPress START to exit.\x1b[0m");
    gfxFlushBuffers();
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START)
            break;
        gspWaitForVBlank();
    }
}

/* the EE FPU chops and flushes denormals: VFP round toward zero (RMode 3),
 * flush-to-zero and default NaN -- the VFP11's "RunFast" mode, in which no
 * operation traps to support code (Horizon has none) */
static void set_fpscr(void)
{
    uint32_t f;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(f));
    f = (f & ~(3u << 22)) | (3u << 22) | (1u << 24) | (1u << 25);
    f &= ~0x9f00u;                      /* no exception traps */
    __asm__ volatile("vmsr fpscr, %0" : : "r"(f));
}

int ygo_game_run(const char *disc_dir, PrintConsole *bottom)
{
    Ps2rtConfig cfg;
    struct stat st;

    s_bottom = bottom;
    consoleSelect(bottom);
    consoleClear();
    fprintf(stderr, "\x1b[1;1H\x1b[33mYu-Gi-Oh! CMC\x1b[0m recompiled, "
            "ps2rt");
    fprintf(stderr, "\x1b[2;1HSTART+SELECT quits. Log:");
    fprintf(stderr, "\x1b[3;1H sdmc:/ygocmc_log.txt");

    s_rgba = (uint8_t *)malloc(GS_OUT_W * GS_OUT_H * 4);
    if (!s_rgba) {
        printf("out of memory (display buffer)\n");
        return 1;
    }
    gfxSetDoubleBuffering(GFX_TOP, true);
    memset(&cfg, 0, sizeof cfg);
    cfg.vram_end = 0x8000;
    cfg.wide = 1.25f;                   /* 400 pixels to 320 */
    cfg.buttons3ds = 1;                 /* "buttons=0": the PS2's symbols */
    cfg.disc_dir = disc_dir;
    cfg.on_frame = on_frame;
    cfg.pad_read = pad_read;
    cfg.clock = clock_ticks;
    cfg.clock_hz = TICKS_PER_SEC;
    cfg.memcard_dir = MEMCARD_DIR;
    printf("memory card (slot 1): %s\n", MEMCARD_DIR);
    if (stat(INPUT_SCRIPT, &st) == 0) {
        cfg.input_script = INPUT_SCRIPT;
        printf("input script: %s\n", INPUT_SCRIPT);
    }
    /* sdmc:/ygocmc_config.txt: "gs=sw" (software GS), "vsyncs=N" (stop
     * after N vsyncs), "shots=V1,V2,..." (screenshots at those vsyncs),
     * "prof=1" (the VU/GS split in the speed lines: two clock reads per VU
     * program, GIF transfer and XGKICK, which cost a few per cent);
     * "prof=2" also times the PICA back end's callbacks (a "pica" line;
     * two clock reads per batch, several per cent more);
     * "frameskip=1" draws and shows every second game frame only (VU1
     * programs that only draw are skipped in between; docs/ygo/perf.md,
     * "Frame skip"); "res=native" (default: render targets at the
     * picture area's 320x240) or "res=full" (512x512, the GS frame at
     * 0.8 x 1); "texmax=N" (textures above N texels are box-filtered to half
     * to N; default 256 with res=native, 0 = no limit with res=full);
     * "mip=0": no mipmaps for the game's textures (gs_pica.c, tex_create);
     * "gpumodels=0": kept models' vertices copied every frame, not drawn
     * from the GPU's copy (gs_pica.c, pool_at); "kick=N": a piece of the
     * frame to the GPU every N draws (32; 12 until run 30); "abtest=N":
     * 8 settings in turn, N seconds each (report_gpu);
     * "vunative=0" runs the hot VU1 modules as recompiled instead of the
     * hand-written C (docs/ygo/vu-microcode.md, "Native modules"),
     * "vunative_from=V" switches them on at vsync V; "vuhle=0" runs the
     * VU1 render chains the GPU can draw itself (ps2recomp/vu/vu_hle.c,
     * with the GPU GS only) on VU1 as before; with threads=2,
     * "gsthread=0|1", "sndthread=0|1", "gscore=1|2" (the GS thread's core), "vucore=1|2"
     * (the VU thread's core) and "core1limit=N" (the share of core 1 asked
     * for, 5-89; default 89 with vucore=1, else 80) and "q1kb=N", "q2kb=N"
     * (the queues' sizes, 256 to 4096, powers of two), "vifcache=0" (model
     * data parsed each time, gsvu.c), "vifthread=0" (VIF1 parsed on the main
     * thread), "models=0" (model batches run their VU1 program each time), "hiddenviews=1" (camera views under
     * full panels drawn too, hle_view.c); "texpack=0": no
     * prepared textures (gs/gs_texpack.c; else TEXPACK_FILE if there),
     * "texpack=check": write by pixels too and compare; "texlearn=KB":
     * memory for transfers learnt while running (default 6144, 0 off);
     * "step=auto|0|N": vsyncs a game frame (step_auto);
     * "texroom=0": the PS2's 4 MB of GS memory for the textures, not 8
     * (hle_draw.c, "More room for textures");
     * "wide=0": the 4:3 picture, not the whole top screen (gs_pica.c,
     * "The whole top screen");
     * "bottom=0": the text console on the bottom screen, the info panel on
     * the top one (bottom3ds.c);
     * "pace=0": no limit at 100 % speed; "ahead=N": the game at most N
     * vsyncs ahead of the GS stage (default 4, 0 no limit);
     * "texlazy=0": prepared transfers are copied into VRAM at once; */
    int want_bottom = 1;
    int want_hw = 1, want_threads = 2, want_pica_prof = 0, want_gss = 1;
    int want_texpack = 1, texlearn_kb = 6144, want_texlazy = 1;
    int res_full = 0, texmax = -1, want_mip = 1, want_hle = 1, hle_test = 0, hle_band = 1, want_coretest = 0;
    FILE *cf = fopen(CONFIG_FILE, "r");
    int have_cfg = cf != NULL;
    if (cf) {
        char line[1024];
        while (fgets(line, sizeof line, cf)) {
            if (!strncmp(line, "gs=sw", 5))
                want_hw = 0;
            else if (!strncmp(line, "threads=", 8))
                want_threads = atoi(line + 8) == 2 ? 2 : 1;
            else if (!strncmp(line, "gsthread=", 9))
                want_gss = atoi(line + 9) != 0;
            else if (!strncmp(line, "cdasync=", 8))
                s_cd_async = atoi(line + 8) != 0;
            else if (!strncmp(line, "profscene=", 10))
                s_prof_scene = atoi(line + 10);
            else if (!strncmp(line, "profmark=", 9))
                ygo_prof_by_mark = atoi(line + 9);
            else if (!strncmp(line, "profat=", 7))
                ygo_prof_at = (unsigned)atoi(line + 7);
            else if (!strncmp(line, "sndthread=", 10))
                s_snd_thread = atoi(line + 10) != 0;
            else if (!strncmp(line, "sndstretch=", 11))
                s_snd_stretch = atoi(line + 11) != 0;
            else if (!strncmp(line, "gscore=", 7))
                s_gss_want = atoi(line + 7) == 1 ? 1 : 2;
            else if (!strncmp(line, "vucore=", 7))
                s_vu_want = atoi(line + 7) == 1 ? 1 : 2;
            else if (!strncmp(line, "core1redirect=1", 15))
                s_keep_redirect = 1;
            else if (!strncmp(line, "coretest=1", 10))
                want_coretest = 1;
            else if (!strncmp(line, "evpoll=", 7))
                s_ev_poll_us = (u32)atoi(line + 7);
            else if (!strncmp(line, "hiddenviews=1", 13))
                cfg.draw_hidden = 1;
            else if (!strncmp(line, "pace=", 5))
                s_pace_on = atoi(line + 5) != 0;
            else if (!strncmp(line, "step=", 5)) {
                s_step_auto = !strncmp(line + 5, "auto", 4);
                cfg.step_fields = s_step_auto ? 0 : (uint32_t)atoi(line + 5);
            }
            else if (!strncmp(line, "bottom=0", 8))
                want_bottom = 0;
            else if (!strncmp(line, "wide=0", 6))
                cfg.wide = 0.0f;
            else if (!strncmp(line, "buttons=0", 9))
                cfg.buttons3ds = 0;
            else if (!strncmp(line, "texroom=0", 9))
                cfg.vram_end = 0;
            else if (!strncmp(line, "ahead=", 6))
                s_ahead = (uint32_t)atoi(line + 6);
            else if (!strncmp(line, "vifthread=0", 11))
                cfg.no_vif_thread = 1;
            else if (!strncmp(line, "models=0", 8))
                cfg.no_vif_models = 1;
            else if (!strncmp(line, "vu1from=", 8))
                cfg.vu1_from = (uint32_t)atoi(line + 8);
            else if (!strncmp(line, "vifcache=0", 10))
                cfg.no_vif_cache = 1;
            else if (!strncmp(line, "q1kb=", 5))
                cfg.q1_bytes = (uint32_t)atoi(line + 5) << 10;
            else if (!strncmp(line, "q2kb=", 5))
                cfg.q2_bytes = (uint32_t)atoi(line + 5) << 10;
            else if (!strncmp(line, "core1limit=", 11))
                s_core1_want = atoi(line + 11);
            else if (!strncmp(line, "prof=1", 6))
                cfg.prof_detail = 1;
            else if (!strncmp(line, "prof=2", 6))
                cfg.prof_detail = want_pica_prof = 1;
            else if (!strncmp(line, "frameskip=1", 11))
                cfg.frameskip = 1;
            else if (!strncmp(line, "res=full", 8))
                res_full = 1;
            else if (!strncmp(line, "res=native", 10))
                res_full = 0;
            else if (!strncmp(line, "texmax=", 7))
                texmax = atoi(line + 7);
            else if (!strncmp(line, "mip=", 4))
                want_mip = atoi(line + 4) != 0;
            else if (!strncmp(line, "gpumodels=", 10))
                gs_pica_set_pool(atoi(line + 10) != 0);
            else if (!strncmp(line, "abtest=", 7))
                s_abtest = atoi(line + 7);
            else if (!strncmp(line, "kick=", 5))
                gs_pica_set_kick(atoi(line + 5));
            else if (!strncmp(line, "hletest=", 8))
                hle_test = atoi(line + 8);
            else if (!strncmp(line, "hleband=", 8))
                hle_band = atoi(line + 8);
            else if (!strncmp(line, "vunative=", 9))
                vu_native_mode = atoi(line + 9) ? 1 : 0;
            else if (!strncmp(line, "vuhle=", 6))
                want_hle = atoi(line + 6) != 0;
            else if (!strncmp(line, "texpack=check", 13))
                want_texpack = 2;
            else if (!strncmp(line, "texlearn=", 9))
                texlearn_kb = atoi(line + 9);
            else if (!strncmp(line, "texlazy=", 8))
                want_texlazy = atoi(line + 8) != 0;
            else if (!strncmp(line, "texpack=", 8))
                want_texpack = atoi(line + 8) != 0;
            else if (!strncmp(line, "vunative_from=", 14))
                s_native_from = (uint32_t)strtoul(line + 14, NULL, 10);
            else if (!strncmp(line, "vsyncs=", 7))
                cfg.max_vsyncs = strtoull(line + 7, NULL, 10);
            else if (!strncmp(line, "taps=", 5)) {
                char *p = line + 5;
                unsigned v;
                int x, y, n;
                while (s_ntaps < 32 && sscanf(p, "%u:%d:%d%n", &v, &x, &y, &n) == 3) {
                    s_taps[s_ntaps].v = v;
                    s_taps[s_ntaps].x = (int16_t)x;
                    s_taps[s_ntaps++].y = (int16_t)y;
                    p += n;
                    if (*p == ',')
                        p++;
                }
            }
            else if (!strncmp(line, "shots=", 6)) {
                char *p = line + 6;
                while (*p && s_nshots < MAX_SHOTS) {
                    char *e;
                    unsigned long v = strtoul(p, &e, 10);
                    if (e == p)
                        break;
                    s_shots[s_nshots++] = (uint32_t)v;
                    p = *e == ',' ? e + 1 : e;
                }
            }
        }
        fclose(cf);
    }
    if (texmax < 0)
        texmax = res_full ? 0 : 256;
    else if (texmax > 0 && texmax < 8)
        texmax = 8;
    /* the GS thread: core 1 unless VU1 asks for it first */
    if (!s_gss_want)
        s_gss_want = s_vu_want == 1 ? 2 : 1;
    /* core 1's share: 80 % (89 was slower, run 30) unless "core1limit=N"
     * says otherwise: the GS thread there was the bound in Area 1 at 80 %
     * (Azahar: 42.8 -> 44.9 vsync/s at 89 %) */
    if (s_core1_want <= 0)
        s_core1_want = 80;
    else if (s_core1_want < 5)
        s_core1_want = 5;
    else if (s_core1_want > 89)
        s_core1_want = 89;
    if (have_cfg)
        printf("config: gsthread %d, gscore %d, vucore %d, core1limit %d (VU thread on core %d "
               "first, GS thread on core %d first%s)\n",
               want_gss, s_gss_want, s_vu_want, s_core1_want, s_vu_want, s_gss_want,
               s_vu_want == s_gss_want ? ", below the VU thread" : ", alone");
    if (have_cfg)
        printf("config: %s: GS %s, threads %d, vsyncs %llu, %d shots, "
               "prof %d, frameskip %d, res %s, texmax %d, mip %d, vunative %d, vuhle %d\n",
               CONFIG_FILE, want_hw ? "hw" : "sw", want_threads,
               (unsigned long long)cfg.max_vsyncs, s_nshots, cfg.prof_detail,
               cfg.frameskip, res_full ? "full" : "native", texmax, want_mip,
               vu_native_mode, want_hle);
    {
        /* the console, for logs from real hardware */
        bool n3ds = false;
        APT_CheckNew3DS(&n3ds);
        /* libctru sets its VRAM pool up at the first vramAlloc (citro3d's,
         * in gs_pica_init): until then vramSpaceFree() says 0 */
        vramFree(vramAlloc(16));
        printf("hw: %s, app memory free %lu KB, linear free %lu KB, "
               "VRAM free %lu KB, build %s %s, " YGO_REV "\n",
               n3ds ? "New 3DS" : "Old 3DS",
               (unsigned long)(osGetMemRegionFree(MEMREGION_APPLICATION) >> 10),
               (unsigned long)(linearSpaceFree() >> 10),
               (unsigned long)(vramSpaceFree() >> 10), __DATE__, __TIME__);
    }
    hidScanInput();
    if (hidKeysHeld() & KEY_R)
        want_hw = 0;
    gs_pica_set_mip(want_mip);
    gs_pica_set_hle_test(hle_test);
    gs_pica_set_hle_band(hle_band);
    if (want_coretest)
        core_test();
    if (s_ev_poll_us)
        printf("config: evpoll %lu (thread events polled every %lu us, no kernel wake-ups)\n",
               (unsigned long)s_ev_poll_us, (unsigned long)s_ev_poll_us);
    if (hle_band != 1)
        printf("config: hleband %d (VU HLE batches drawn within %d times the target)\n", hle_band, hle_band);
    if (hle_test)
        printf("config: hletest %d (VU HLE test: 1 no HLE draws, 2 no texgen, 3 no clipping, 4 batches leaving the target as packets, 5 minimal shader, 6 position-only vertices, 7 two infinite lights as local ones)\n", hle_test);
    gs_pica_set_bottom(want_bottom);
    s_hw = want_hw && gs_pica_init(res_full, texmax);
    const int bottom_on = s_hw && gs_pica_has_bottom() && bottom_init(disc_dir, s_bottom);
    printf("bottom screen: %s\n", bottom_on ? "map, chart, background" : "console");
    if (!s_hw)
        cfg.wide = 0.0f;
    gs_pica_set_wide(cfg.wide > 0.0f);
    printf("picture: %s\n", cfg.wide > 0.0f ? "the whole top screen" : "4:3");
    /* the VU1 chains the GPU draws itself (it clips: no clip check) */
    if (s_hw && want_hle) {
        vu_hle_mode = 1;
        vu_hle_clipcheck = 0;
        vu_hle_flat = 0;
        vu_hle_exact = 0;
    }
    if (s_hw && want_pica_prof)
        gs_pica_set_prof(1);
    if (want_texpack) {
        int n = gs_texpack_load(TEXPACK_FILE, want_texpack == 2);
        if (n >= 0)
            printf("texpack: %s, %d textures, %llu KB%s\n", TEXPACK_FILE, n,
                   (unsigned long long)(gs_tp_stats.bytes >> 10),
                   want_texpack == 2 ? " (check)" : "");
        else if (n != -1)
            printf("texpack: %s not loaded (%d)\n", TEXPACK_FILE, n);
    }
    if (s_hw && texlearn_kb > 0 && want_texpack != 2) {
        gs_texlearn((size_t)(texlearn_kb > 16384 ? 16384 : texlearn_kb) << 10);
        printf("texlearn: up to %d KB\n", texlearn_kb > 16384 ? 16384 : texlearn_kb);
    }
    gs_lazy_on = s_hw && want_texlazy;
    /* the GS stage by part ("gst" line): a tick read at each switch,
     * whose own cost is measured here once */
    if (cfg.prof_detail) {
        gs_set_prof_clock(clock_ticks);
        gs_cat_long_ticks = TICKS_PER_SEC / 100;   /* stretches of 10 ms and more */
        u64 best = ~0ull;
        for (int r = 0; r < 8; r++) {
            u64 t0 = svcGetSystemTick();
            for (int i = 0; i < 256; i++)
                (void)clock_ticks();
            u64 dt = svcGetSystemTick() - t0;
            if (dt < best)
                best = dt;
        }
        s_tick_cost = (double)best / 256.0;
        printf("gst: a clock read (svcGetSystemTick) takes %.0f ns\n",
               s_tick_cost * 1e9 / (double)TICKS_PER_SEC);
    }
    /* the texture path's parts ("tex" line): a few clock reads per
     * texture lookup, cheap enough for prof=1 */
    if (s_hw && cfg.prof_detail)
        gs_hw_set_clock(clock_ticks);
    printf("GS: %s\n", s_hw ? "PICA200 (gs_pica.c)" : "software (gs/)");
    fprintf(stderr, "\x1b[5;1H\x1b[2KGS: %s", s_hw ? "GPU" : "software (R held)");
    /* VIF1/VU1 on a second core: with the GPU back end only (the
     * software GS stays serial) */
    if (want_threads == 2 && s_hw) {
        cfg.gs_thread = &s_threads;
        cfg.gs_stage_thread = want_gss;
        if (want_gss)
            aptHook(&s_apt_cookie, apt_hook, NULL);
    }
    printf("threads: %s\n", !cfg.gs_thread ? "serial"
                           : want_gss ? "VIF1/VU1 on a second core, the GS "
                                        "stage on a third thread"
                                      : "VIF1/VU1 on a second core, GS in "
                                        "the main thread's waits");
    set_fpscr();
    snd_init();
    ygo_game_report_memory("before boot");
    printf("clock: %u ticks/s\n", (unsigned)TICKS_PER_SEC);
    snap(&s_prev);
    s_first = s_prev;
    s_running = 1;
    atexit(at_exit);
    watchdog_start();
    ygo_prof_start();         /* EE_PROF builds only (prof3ds.c) */
    if (cfg.prof_detail)
        ygo_pmu_start();
    int rc = ps2rt_run(&cfg);
    ygo_pmu_stop();
    s_ev_quit = 1;
    watchdog_stop();
    s_running = 0;
    snd_exit();
    Snap end;
    snap(&end);
    report(&s_first, &end, "run", 10);
    if (s_hw) {
        const GSHwStats *h = gs_hw_stats();
        printf("gshw: %llu prims, %llu triangles, %llu state builds; textures %llu hits "
               "%llu misses (%llu KB decoded) %llu evictions; downloads %llu uploads %llu target copies %llu; "
               "reads of targets: texture %llu CLUT %llu local->host %llu local->local %llu; "
               "writes into targets: host->local %llu local->local %llu\n",
               (unsigned long long)h->prims, (unsigned long long)h->tris,
               (unsigned long long)h->state_builds, (unsigned long long)h->tex_hits,
               (unsigned long long)h->tex_misses, (unsigned long long)(h->tex_bytes >> 10),
               (unsigned long long)h->tex_evictions, (unsigned long long)h->downloads,
               (unsigned long long)h->uploads, (unsigned long long)h->target_copies,
               (unsigned long long)h->rb_texture,
               (unsigned long long)h->rb_clut, (unsigned long long)h->rb_local_host,
               (unsigned long long)h->rb_local_local, (unsigned long long)h->wr_host_local,
               (unsigned long long)h->wr_local_local);
        for (int i = 0; i < GSHW_APPROX_COUNT; i++)
            if (h->approx[i])
                printf("gshw: approximation %d in %llu prims\n", i,
                       (unsigned long long)h->approx[i]);
        gs_pica_exit();
    }
    bottom_console();
    ygo_game_report_memory("after the run");
    core1_exit();
    printf("ps2rt stopped: exit code %d\n", rc);
    fflush(stdout);
    return rt.quit && rc == 0 ? 0 : rc;
}
