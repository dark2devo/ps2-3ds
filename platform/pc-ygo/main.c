#define _GNU_SOURCE 1
/*
 * main.c -- ygo_pc: the headless PC runner of the recompiled Yu-Gi-Oh! CMC.
 *
 *   ygo_pc --disc DIR [--elf FILE] [--frames N] [--vsyncs N]
 *          [--input SCRIPT] [--trace syscalls,rpc,dma,gs,irq,thread,hw,file]
 *          [--dump-dir DIR] [--probe HEXADDR,...|all[@VSYNC]]
 *          [--savedir DIR] [--memcard DIR|none] [--wav FILE]
 *          [--profile N] [--threads 1|2] [--gs-thread 0|1]
 *
 * --profile N: every N vsyncs, host milliseconds per vsync split into EE
 * code (with the rest of the runtime), VU programs, GS work and the SPU2
 * mixer (CLOCK_MONOTONIC, rt.prof_*; the 3DS host prints the same split).
 *
 * The memory card in slot 1 is the host directory --memcard, by default
 * <savedir>/mc0 (savedir default: "save" in the current directory);
 * "--memcard none" leaves slot 1 empty. Slot 2 is always empty.
 *
 * --wav FILE: the mixed sound (48 kHz stereo s16, one field of frames per
 * vblank in virtual time) as a WAV file; the header is kept valid after
 * every field, so a run that stops early still leaves a playable file.
 *
 * --threads 2: VIF1, VU1, the GIF and the GS model on a second (POSIX)
 * thread, as on the 3DS (ps2rt/gsvu.c, docs/ygo/threads.md), to check that
 * the threaded mode gives the serial mode's frames and to look for races.
 * The default, --threads 1, is serial and deterministic. With --threads 2
 * the GS stage (the GIF and the GS model) runs on a third thread, as on
 * the 3DS; --gs-thread 0 keeps it in the main thread's waits (the 3DS's
 * "gsthread=0").
 */
#include <errno.h>
#include <fcntl.h>
#include <fenv.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "ps2rt.h"
#include "rt.h"
#include "sound_out.h"
#include "gs.h"
#include "vu_state.h"
#include "vu_hle.h"
#include "../../gs/tools/png_write.h"
#include <signal.h>
#include <ucontext.h>

/* PS2RT_SAMPLE=from,to,file: the main thread's instruction address
 * sampled every 100 us of its CPU time while vsync is in [from, to),
 * written as raw 64-bit addresses (no per-call instrumentation) */
static uint64_t *smp_buf;
static size_t smp_n, smp_cap;
static uint32_t smp_from, smp_to;
static void smp_handler(int sig, siginfo_t *si, void *uc)
{
    (void)sig; (void)si;
    if (rt.vsync_count < smp_from || rt.vsync_count >= smp_to || smp_n >= smp_cap)
        return;
    smp_buf[smp_n++] = (uint64_t)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
}
static const char *smp_file;
static void smp_write(void)
{
    FILE *f = fopen(smp_file, "wb");
    if (f) {
        extern int main(int, char **);
        uint64_t m = (uint64_t)(uintptr_t)&main;
        fwrite(&m, 8, 1, f);            /* the load base: main's address */
        fwrite(smp_buf, 8, smp_n, f);
        fclose(f);
    }
    fprintf(stderr, "sampler: %zu samples to %s\n", smp_n, smp_file);
}
static void smp_start(void)
{
    const char *e = getenv("PS2RT_SAMPLE");
    static char path[512];
    unsigned a, b;
    if (!e || sscanf(e, "%u,%u,%511s", &a, &b, path) != 3)
        return;
    smp_from = a;
    smp_to = b;
    smp_file = path;
    smp_cap = 1u << 24;
    smp_buf = (uint64_t *)malloc(smp_cap * 8);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = smp_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGRTMIN, &sa, NULL);
    struct sigevent sev;
    memset(&sev, 0, sizeof sev);
    sev.sigev_notify = SIGEV_THREAD_ID;
    sev.sigev_signo = SIGRTMIN;
    sev._sigev_un._tid = (int)gettid();
    timer_t t;
    if (timer_create(CLOCK_THREAD_CPUTIME_ID, &sev, &t) != 0) {
        perror("timer_create");
        return;
    }
    struct itimerspec its = { { 0, 5000 }, { 0, 5000 } };
    timer_settime(t, 0, &its, NULL);
    atexit(smp_write);
}

/* --frameskip: the 3DS's pictures (platform/3ds-ygo/game3ds.c, on_frame):
 * once per game frame, or every 60 fields when nothing flips; 1 if this
 * vsync shows one */
static int fs_shown(uint32_t vsync)
{
    static uint32_t last_flips, last_steps, last_vsync;
    if ((rt.flips != last_flips && rt.frame_steps != last_steps) ||
        vsync - last_vsync >= 60) {
        last_flips = rt.flips;
        last_steps = rt.frame_steps;
        last_vsync = vsync;
        return ps2rt_frame_shown();
    }
    return 0;
}

/* --step-fields: at least N vsyncs a game frame, from a vsync on */
static uint32_t step_fields, step_fields_from;

static uint32_t ex_vsync;       /* --explore, below */
static void explore(uint32_t vsync);

/* each vsync: the displayed picture as a PNG when it changed; with
 * --frameskip, looked at only where the 3DS would show a picture */
static void on_frame(uint32_t vsync, void *user)
{
    static uint8_t rgba[GS_OUT_W * GS_OUT_H * 4];
    static uint64_t last_hash;
    const char *dir = (const char *)user;
    int w = 0, h = 0;
    if (step_fields && vsync >= step_fields_from)
        rt.step_fields = step_fields;
    if (ex_vsync)
        explore(vsync);
    if (rt.frameskip && !fs_shown(vsync))
        return;
    if (!dir)
        return;
    ps2rt_gs_sync();
    if (!gs_readback_display(rgba, &w, &h))
        return;
    uint64_t hash = 1469598103934665603ull;
    for (size_t i = 0; i < (size_t)w * (size_t)h * 4; i++)
        hash = (hash ^ rgba[i]) * 1099511628211ull;
    if (hash == last_hash)
        return;
    last_hash = hash;
    char path[1024];
    snprintf(path, sizeof path, "%s/frame_%05u.png", dir, vsync);
    png_write_rgba(path, rgba, w, h);
}

/* ---- --explore VSYNC:DIR: the game steered by hand, with states ----
 * At the vsync the process stops and reads commands from the FIFO
 * DIR/start: "NAME N [calls] [poke ADDR SIZE VALUE ...] [BUTTONS:VSYNCS ...]"
 * forks a copy that sets the memory (hex address and value, 1, 2 or 4
 * bytes), plays the buttons (hex, as in an input script) for that long each, runs to N
 * vsyncs, writes DIR/NAME.png and DIR/NAME.ram (the EE's 32 MB), and waits
 * in turn at the FIFO DIR/NAME; with "calls" every function entry on the
 * way goes to DIR/NAME.calls, and it ends there. The one forked from stays as it was. "quit"
 * ends a process. One command at a time to a state (a second in the pipe
 * is lost). All of them share two processors at the lowest priority; one
 * that runs EX_RUN_S + a second a vsync, or waits EX_IDLE_S, is killed by
 * its alarm, so none is left behind. With --threads 1 only (a fork copies one thread). tools/ygo_explore.py sends the commands. */
#define EX_RUN_S 60
#define EX_IDLE_S 1800
static char ex_dir[512], ex_name[64] = "start";
static struct { uint32_t until, buttons; } ex_play[256];
static int ex_n, ex_calls;

static void ex_pad(uint16_t *buttons, uint8_t sticks[4], void *user)
{
    (void)user;
    (void)sticks;
    for (int i = 0; i < ex_n; i++)
        if (rt.vsync_count < ex_play[i].until) {
            uint32_t b = ex_play[i].buttons;
            if (b >> 16)                /* bit 31, row, column: the cursor there */
                ps2rt_cursor_jump((int)(b >> 16 & 255u), (int)(b >> 24 & 127u)), ex_play[i].buttons = 0;
            else
                *buttons = (uint16_t)b;
            return;
        }
}

/* after a fork: the open files again, at their places, as descriptions of
 * this process's own (a shared one's place moves under the other's feet) */
static void ex_reopen(void)
{
    for (int fd = 3; fd < 256; fd++) {
        char p[64];
        struct stat st;
        if (fstat(fd, &st) || !S_ISREG(st.st_mode))
            continue;
        snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
        int fl = fcntl(fd, F_GETFL), n = open(p, fl & O_ACCMODE);
        if (n < 0)
            continue;
        lseek(n, lseek(fd, 0, SEEK_CUR), SEEK_SET);
        dup2(n, fd);
        close(n);
    }
}

static void ex_save(void)
{
    static uint8_t rgba[GS_OUT_W * GS_OUT_H * 4];
    char path[700], tmp[700];
    int w = 0, h = 0;
    ps2rt_gs_sync();
    snprintf(path, sizeof path, "%s/%s.png", ex_dir, ex_name);
    if (gs_readback_display(rgba, &w, &h))
        png_write_rgba(path, rgba, w, h);
    snprintf(path, sizeof path, "%s/%s.ram", ex_dir, ex_name);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (f) {
        fwrite(rt.ram, 1, EE_RAM_SIZE, f);
        fclose(f);
        rename(tmp, path);              /* there: all of it is */
    }
    const uint32_t c = ps2rt_card_word();       /* the 3DS's bottom card */
    fprintf(stderr, "state %s: vsync %u, card %08x (monster %u, level %u, EXP %u)\n", ex_name,
            ex_vsync, c, c >> 5 & 511u, c >> 16 & 15u, c >> 20);
}

static void explore(uint32_t vsync)
{
    if (vsync < ex_vsync)
        return;
    ex_save();
    if (ex_calls) {
        fflush(NULL);
        _exit(0);
    }
    alarm(EX_IDLE_S);
    char fifo[700], line[4096];
    snprintf(fifo, sizeof fifo, "%s/%s", ex_dir, ex_name);
    /* (only a FIFO waits for its reader: from a plain file the same command
     * would come for ever, each time a new copy) */
    struct stat st;
    if ((mkfifo(fifo, 0600) && errno != EEXIST) || stat(fifo, &st) || !S_ISFIFO(st.st_mode))
        _exit(1);
    signal(SIGCHLD, SIG_IGN);
    for (;;) {
        FILE *f = fopen(fifo, "r");
        if (!f)
            _exit(1);
        const int got = fgets(line, sizeof line, f) != NULL;
        fclose(f);
        if (!got)
            continue;
        alarm(EX_IDLE_S);
        char name[64];
        unsigned n, b, k;
        int at;
        if (!strncmp(line, "quit", 4))
            _exit(0);
        if (sscanf(line, "%63s %u%n", name, &n, &at) != 2)
            continue;
        fflush(NULL);
        if (fork())
            continue;
        alarm(EX_RUN_S + n);            /* (a fork has none) */
        ex_reopen();
        snprintf(ex_name, sizeof ex_name, "%s", name);
        ex_vsync = vsync + n;
        ex_n = 0;
        uint32_t v = vsync;
        ex_calls = !strncmp(line + at, " calls", 6);
        if (ex_calls) {
            at += 6;
            snprintf(fifo, sizeof fifo, "%s/%s.calls", ex_dir, ex_name);
            if (!freopen(fifo, "w", stdout) || dup2(fileno(stdout), 2) < 0)
                _exit(1);
            ps2rt_probe_all();
        }
        int step;
        for (unsigned a, z, w; sscanf(line + at, " poke %x %u %x%n", &a, &z, &w, &step) == 3; at += step)
            if ((z == 1 || z == 2 || z == 4) && a < EE_RAM_SIZE - 4u)
                memcpy(rt.ram + a, &w, z);
        for (const char *s = line + at; ex_n < 256 && sscanf(s, " %x:%u%n", &b, &k, &at) == 2; s += at) {
            ex_play[ex_n].buttons = b;
            ex_play[ex_n++].until = v += k;
        }
        return;
    }
}

/* --wav: append each field's frames, keep the RIFF sizes current */
static void wav_header(FILE *f, uint32_t frames)
{
    uint32_t data = frames * 4;
    uint8_t h[44];
    memcpy(h, "RIFF", 4);
    uint32_t v = 36 + data;
    memcpy(h + 4, &v, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    v = 16; memcpy(h + 16, &v, 4);
    uint16_t w = 1; memcpy(h + 20, &w, 2);          /* PCM */
    w = 2; memcpy(h + 22, &w, 2);                   /* stereo */
    v = SND_OUT_RATE; memcpy(h + 24, &v, 4);
    v = SND_OUT_RATE * 4; memcpy(h + 28, &v, 4);
    w = 4; memcpy(h + 32, &w, 2);
    w = 16; memcpy(h + 34, &w, 2);
    memcpy(h + 36, "data", 4);
    memcpy(h + 40, &data, 4);
    fseek(f, 0, SEEK_SET);
    fwrite(h, 1, sizeof h, f);
    fseek(f, 0, SEEK_END);
}

static FILE *wav_f;
static uint32_t wav_frames;

static void wav_sink(const int16_t *lr, uint32_t frames, void *user)
{
    (void)user;
    fwrite(lr, 4, frames, wav_f);   /* little-endian host */
    wav_frames += frames;
    wav_header(wav_f, wav_frames);
}

/* ---- --threads 2 ----------------------------------------------------------- */

typedef struct PcEvent {
    pthread_mutex_t m;
    pthread_cond_t  c;
    int             set;
} PcEvent;

static pthread_t gs_th;
static void (*gs_fn)(void *arg);
static void *gs_arg;

static void *gs_entry(void *unused)
{
    (void)unused;
    fesetround(FE_TOWARDZERO);
    gs_fn(gs_arg);
    return NULL;
}

static int th_start(void (*fn)(void *arg), void *arg)
{
    gs_fn = fn;
    gs_arg = arg;
    return pthread_create(&gs_th, NULL, gs_entry, NULL);
}

static void th_join(void)
{
    pthread_join(gs_th, NULL);
}

/* the GS stage's thread (--gs-thread 1, the default with --threads 2) */
static pthread_t gss_th;
static void (*gss_fn)(void *arg);
static void *gss_arg;

static void *gss_entry(void *unused)
{
    (void)unused;
    fesetround(FE_TOWARDZERO);
    gss_fn(gss_arg);
    return NULL;
}

static int th_start_gs(void (*fn)(void *arg), void *arg)
{
    gss_fn = fn;
    gss_arg = arg;
    return pthread_create(&gss_th, NULL, gss_entry, NULL);
}

static void th_join_gs(void)
{
    pthread_join(gss_th, NULL);
}

static void *ev_new(void)
{
    PcEvent *e = (PcEvent *)calloc(1, sizeof *e);
    if (e) {
        pthread_mutex_init(&e->m, NULL);
        pthread_cond_init(&e->c, NULL);
    }
    return e;
}

static void ev_signal(void *p)
{
    PcEvent *e = (PcEvent *)p;
    pthread_mutex_lock(&e->m);
    e->set = 1;
    pthread_cond_signal(&e->c);
    pthread_mutex_unlock(&e->m);
}

static void ev_wait(void *p)
{
    PcEvent *e = (PcEvent *)p;
    pthread_mutex_lock(&e->m);
    while (!e->set)
        pthread_cond_wait(&e->c, &e->m);
    e->set = 0;
    pthread_mutex_unlock(&e->m);
}

static const Ps2rtThreadOps pc_threads = {
    th_start, th_join, ev_new, ev_signal, ev_wait, th_start_gs, th_join_gs,
    NULL                    /* sound: mixed in step with the EE (exact) */
};

/* ---- --profile ----------------------------------------------------------- */

static uint32_t prof_every;
static struct { uint64_t t, vu, gs, gsvu, snd, wait, idle, ee_idle, gss_idle;
                uint32_t vsync, steps; }
    prof_last;

static uint64_t clock_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void prof_report(void)
{
    uint64_t now = clock_ns();
    uint32_t n = rt.vsync_count - prof_last.vsync;
    if (!n)
        return;
    double wall = (double)(now - prof_last.t);
    double gsvu = (double)(rt.prof_gs_in_vu - prof_last.gsvu);
    double vu = (double)(rt.prof_vu - prof_last.vu) - gsvu;
    double gs = (double)(rt.prof_gs - prof_last.gs);
    double snd = (double)(rt.prof_snd - prof_last.snd);
    double k = 1e-6 / n;
    if (rt.gs_thread) {
        /* main thread: EE code and runtime, sound, and in its waits the
         * GS stage (GS work) or idle; VU thread: VU1 and the VIF1 parser,
         * idle otherwise */
        double wait = (double)(rt.prof_wait - prof_last.wait);
        double ee_idle = (double)(rt.prof_ee_idle - prof_last.ee_idle);
        double busy = wall - (double)(rt.prof_gs_idle - prof_last.idle);
        double ee = wall - wait - snd;
        if (rt.gs_stage_thread) {
            double gbusy = wall - (double)(rt.prof_gss_idle - prof_last.gss_idle);
            printf("profile vsync %u..%u (%u frame steps): %.3f ms/vsync; main "
                   "thread: EE %.3f + SND %.3f + wait %.3f (idle %.3f); VU "
                   "thread: VU %.3f + VIF+other %.3f + idle %.3f; GS thread: "
                   "GS %.3f + other %.3f + idle %.3f\n",
                   (unsigned)prof_last.vsync, (unsigned)rt.vsync_count,
                   (unsigned)(rt.frame_steps - prof_last.steps), wall * k,
                   ee * k, snd * k, wait * k, ee_idle * k, vu * k,
                   (busy - vu) * k, (wall - busy) * k, gs * k,
                   (gbusy - gs) * k, (wall - gbusy) * k);
        } else
        printf("profile vsync %u..%u (%u frame steps): %.3f ms/vsync; main "
               "thread: EE %.3f + SND %.3f + GS %.3f + other wait %.3f + idle "
               "%.3f; VU thread: VU %.3f + VIF+other %.3f + idle %.3f\n",
               (unsigned)prof_last.vsync, (unsigned)rt.vsync_count,
               (unsigned)(rt.frame_steps - prof_last.steps), wall * k,
               ee * k, snd * k, gs * k, (wait - ee_idle - gs) * k,
               ee_idle * k, vu * k, (busy - vu) * k, (wall - busy) * k);
    } else {
        double ee = wall - vu - gs - snd;
        printf("profile vsync %u..%u (%u frame steps): %.3f ms/vsync = EE "
               "%.3f + VU %.3f + GS %.3f + SND %.3f\n",
               (unsigned)prof_last.vsync, (unsigned)rt.vsync_count,
               (unsigned)(rt.frame_steps - prof_last.steps), wall * k,
               ee * k, vu * k, gs * k, snd * k);
    }
    prof_last.t = now;
    prof_last.vu = rt.prof_vu;
    prof_last.gs = rt.prof_gs;
    prof_last.gsvu = rt.prof_gs_in_vu;
    prof_last.snd = rt.prof_snd;
    prof_last.wait = rt.prof_wait;
    prof_last.idle = rt.prof_gs_idle;
    prof_last.ee_idle = rt.prof_ee_idle;
    prof_last.gss_idle = rt.prof_gss_idle;
    prof_last.vsync = rt.vsync_count;
    prof_last.steps = rt.frame_steps;
}

/* YGO_VU_PROF=1 with --profile: the hottest VU modules of each window
 * (host time inside the module's code, the GS's XGKICK work left out) */
static int vu_prof_on;

static int cmp_desc(const void *a, const void *b)
{
    const uint64_t *x = (const uint64_t *)a, *y = (const uint64_t *)b;
    return x[0] < y[0] ? 1 : x[0] > y[0] ? -1 : 0;
}

static void vu_prof_report(uint32_t n)
{
    static uint64_t row[256][4];   /* ns, pairs, calls, module */
    uint32_t m, k, nm = vu_nmodules < 256 ? vu_nmodules : 256;
    uint64_t tot = 0;
    memset(row, 0, sizeof row);
    for (m = 0; m < nm; m++)
        row[m][3] = m;
    for (k = 0; k < VU_PROF_PAIRS; k++) {
        if (!vu_prof.calls[k])
            continue;
        for (m = 0; m < nm; m++)
            if (k * 8 >= vu_modules[m].entry && k * 8 < vu_modules[m].end)
                break;
        if (m == nm)
            continue;
        row[m][0] += vu_prof.ns[k];
        row[m][1] += vu_prof.pairs[k];
        row[m][2] += vu_prof.calls[k];
        tot += vu_prof.ns[k];
    }
    qsort(row, nm, sizeof row[0], cmp_desc);
    for (m = 0; m < nm && m < 12 && row[m][0]; m++)
        printf("  vu %-34s %6.3f ms/vsync %5.1f %%  %8.0f pairs/vsync "
               "%6.0f calls/vsync\n", vu_modules[row[m][3]].name,
               row[m][0] * 1e-6 / n, 100.0 * (double)row[m][0] / (double)tot,
               (double)row[m][1] / n, (double)row[m][2] / n);
    memset(vu_prof.calls, 0, sizeof vu_prof.calls);
    memset(vu_prof.pairs, 0, sizeof vu_prof.pairs);
    memset(vu_prof.ns, 0, sizeof vu_prof.ns);
}

static void on_frame_prof(uint32_t vsync, void *user)
{
    if (user)
        on_frame(vsync, user);
    if (rt.vsync_count - prof_last.vsync >= prof_every) {
        uint32_t n = rt.vsync_count - prof_last.vsync;
        prof_report();
        if (vu_prof_on)
            vu_prof_report(n);
    }
}

/* the native VU modules: runs, declines (the recompiled block ran), and
 * in check mode the runs compared and those that differed */
static void native_report(void)
{
    for (int k = 0; k < VU_NATIVE_N; k++)
        printf("vu native %-26s ran %u declined %u checked %u differ %u "
               "exact-path vertices %u\n",
               vu_native_name(k), (unsigned)vu_native_stats.ran[k],
               (unsigned)vu_native_stats.declined[k],
               (unsigned)vu_native_stats.checked[k],
               (unsigned)vu_native_stats.mismatched[k],
               (unsigned)vu_native_stats.exact_vtx[k]);
}

/* the VU1 chains taken over (vu_hle.c) */
static void hle_report(void)
{
    printf("views hidden under panels, not drawn: %u\n", rt.views_hidden);
    printf("vif cache: hits %u learnt %u changed %u stale %u flushes %u\n",
           rt.vc_hits, rt.vc_learnt, rt.vc_changed, rt.vc_stale, rt.vc_flushes);
    printf("model batches without their program: %u (templates %u)\n",
           rt.vt_models, rt.vt_tmpls);
    printf("vu hle: taken %u (%u vertices), declined %u (clip stage would clip %u), "
           "checked %u differ %u\n",
           (unsigned)vu_hle_stats.runs, (unsigned)vu_hle_stats.verts,
           (unsigned)vu_hle_stats.declined, (unsigned)vu_hle_stats.clipped,
           (unsigned)vu_hle_stats.checked, (unsigned)vu_hle_stats.mismatched);
    for (int k = 0; k < 256; k++)
        if (vu_hle_stats.kind_runs[k])
            printf("  kind %02x: %u\n", k, (unsigned)vu_hle_stats.kind_runs[k]);
}

static void usage(void)
{
    fprintf(stderr,
            "usage: ygo_pc --disc DIR [--elf FILE] [--frames N] [--vsyncs N]\n"
            "              [--input SCRIPT] [--trace LIST] [--dump-dir DIR]\n"
            "              [--probe HEXADDR,...|all[@VSYNC]] [--savedir DIR]\n"
            "              [--memcard DIR|none] [--wav FILE] [--profile N]\n"
            "              [--threads 1|2] [--frameskip]\n"
            "              [--step-fields N[:VSYNC]] [--vram-end BLOCK] [--wide RATIO] [--buttons3ds] [--explore VSYNC:DIR]\n"
            "              [--vu-native 0|1|check] [--vu-hle 0|1|check]\n"
            "              [--texpack FILE] [--texpack-check] [--tex-capture FILE]\n"
            "  LIST: syscalls,rpc,dma,gs,irq,thread,hw,file,call,all\n");
    exit(64);
}

int main(int argc, char **argv)
{
    smp_start();
    const char *texpack = NULL, *tex_capture = NULL;
    int texpack_check = 0;
    Ps2rtConfig cfg;
    int gs_stage = 1;
    const char *savedir = "save", *memcard = NULL;
    static char memcard_buf[1024];
    memset(&cfg, 0, sizeof cfg);
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--disc") && v) cfg.disc_dir = argv[++i];
        else if (!strcmp(a, "--elf") && v) cfg.elf_path = argv[++i];
        else if (!strcmp(a, "--frames") && v)
            cfg.max_frames = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "--vsyncs") && v)
            cfg.max_vsyncs = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(a, "--input") && v) cfg.input_script = argv[++i];
        else if (!strcmp(a, "--trace") && v)
            cfg.trace = ps2rt_parse_trace(argv[++i]);
        else if (!strcmp(a, "--dump-dir") && v) cfg.dump_dir = argv[++i];
        else if (!strcmp(a, "--texpack") && v) texpack = argv[++i];
        else if (!strcmp(a, "--texpack-check")) texpack_check = 1;
        else if (!strcmp(a, "--tex-capture") && v) tex_capture = argv[++i];
        else if (!strcmp(a, "--probe") && v) cfg.probe = argv[++i];
        else if (!strcmp(a, "--savedir") && v) savedir = argv[++i];
        else if (!strcmp(a, "--memcard") && v) memcard = argv[++i];
        else if (!strcmp(a, "--profile") && v)
            prof_every = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "--frameskip")) cfg.frameskip = 1;
        else if (!strcmp(a, "--explore") && v && sscanf(v, "%u:%511s", &ex_vsync, ex_dir) == 2)
            i++, cfg.pad_read = ex_pad;
        else if (!strcmp(a, "--vram-end") && v)
            cfg.vram_end = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "--buttons3ds")) cfg.buttons3ds = 1;
        else if (!strcmp(a, "--wide") && v) cfg.wide = (float)atof(argv[++i]);
        else if (!strcmp(a, "--step-fields") && v) {    /* N[:from this vsync] */
            char *e;
            step_fields = (uint32_t)strtoul(argv[++i], &e, 0);
            if (*e == ':')
                step_fields_from = (uint32_t)strtoul(e + 1, NULL, 0);
        }
        else if (!strcmp(a, "--vu-native") && v) {
            const char *m = argv[++i];
            vu_native_mode = !strcmp(m, "check") ? 2 : atoi(m) ? 1 : 0;
        }
        else if (!strcmp(a, "--draw-hidden")) cfg.draw_hidden = 1;
        else if (!strcmp(a, "--no-vif-thread")) cfg.no_vif_thread = 1;
        else if (!strcmp(a, "--no-vif-models")) cfg.no_vif_models = 1;
        else if (!strcmp(a, "--vu1-from") && v) cfg.vu1_from = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(a, "--no-vif-cache")) cfg.no_vif_cache = 1;
        else if (!strcmp(a, "--cd-delay") && v) cfg.cd_delay = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(a, "--q1kb") && v) {
            cfg.q1_bytes = (uint32_t)atoi(v) << 10;
            i++;
        }
        else if (!strcmp(a, "--q2kb") && v) {
            cfg.q2_bytes = (uint32_t)atoi(v) << 10;
            i++;
        }
        else if (!strcmp(a, "--vu-hle") && v) {
            const char *m = argv[++i];
            vu_hle_mode = !strcmp(m, "check") ? 2 : atoi(m) ? 1 : 0;
        }
        else if (!strcmp(a, "--threads") && v) {
            int n = atoi(argv[++i]);
            if (n != 1 && n != 2)
                usage();
            cfg.gs_thread = n == 2 ? &pc_threads : NULL;
        }
        else if (!strcmp(a, "--gs-thread") && v)
            gs_stage = atoi(argv[++i]) != 0;
        else if (!strcmp(a, "--wav") && v) {
            wav_f = fopen(argv[++i], "wb");
            if (!wav_f) {
                perror(argv[i]);
                return 1;
            }
            wav_header(wav_f, 0);
            snd_out_set_sink(wav_sink, NULL);
        }
        else usage();
    }
    if (!cfg.disc_dir)
        usage();
    cfg.gs_stage_thread = gs_stage;
    if (!memcard) {
        snprintf(memcard_buf, sizeof memcard_buf, "%s/mc0", savedir);
        cfg.memcard_dir = memcard_buf;
    } else if (strcmp(memcard, "none")) {
        cfg.memcard_dir = memcard;
    }
    if (cfg.dump_dir) {
        mkdir(cfg.dump_dir, 0777);
        cfg.on_frame_user = (void *)cfg.dump_dir;
    }
    if (cfg.dump_dir || cfg.frameskip || step_fields || ex_vsync)
        cfg.on_frame = on_frame;
    if (prof_every) {
        cfg.clock = clock_ns;
        cfg.clock_hz = 1000000000u;
        cfg.prof_detail = 1;
        cfg.on_frame = on_frame_prof;
        prof_last.t = clock_ns();
        if (getenv("YGO_VU_PROF")) {
            vu_prof_on = 1;
            vu_prof.clock = clock_ns;
            vu_prof.excl = &rt.prof_gs_in_vu;
        }
    }
    /* the EE FPU chops: round toward zero for all host float code */
    if (texpack) {
        int n = gs_texpack_load(texpack, texpack_check);
        if (n < 0) {
            fprintf(stderr, "%s: not a texture pack (%d)\n", texpack, n);
            return 1;
        }
        printf("texpack: %s, %d textures, %llu KB%s\n", texpack, n,
               (unsigned long long)(gs_tp_stats.bytes >> 10),
               texpack_check ? " (check)" : "");
    }
    if (tex_capture && gs_texpack_capture(tex_capture) < 0) {
        perror(tex_capture);
        return 1;
    }
    if (ex_vsync) {
        if (mkdir(ex_dir, 0777) && errno != EEXIST) {
            perror(ex_dir);
            return 1;
        }
        cpu_set_t two;
        CPU_ZERO(&two);
        CPU_SET(0, &two);
        CPU_SET(1, &two);
        if (sched_setaffinity(0, sizeof two, &two) || setpriority(PRIO_PROCESS, 0, 19)) {
            perror("--explore");
            return 1;
        }
        alarm(900);                     /* to the first stop */
    }
    fesetround(FE_TOWARDZERO);
    int rc = ps2rt_run(&cfg);
    if (texpack || tex_capture) {
        gs_texpack_close();
        printf("texpack: %llu hits (%llu MB; %llu already in place, %llu MB), "
               "%llu hashed before the GS stage, %llu misses, %llu check fails; "
               "%llu captured, %llu not whole blocks\n",
               (unsigned long long)gs_tp_stats.hits,
               (unsigned long long)(gs_tp_stats.hit_bytes >> 20),
               (unsigned long long)gs_tp_stats.skips,
               (unsigned long long)(gs_tp_stats.skip_bytes >> 20),
               (unsigned long long)gs_tp_stats.hinted,
               (unsigned long long)gs_tp_stats.misses,
               (unsigned long long)gs_tp_stats.check_fails,
               (unsigned long long)gs_tp_stats.captured,
               (unsigned long long)gs_tp_stats.capture_partial);
    }
    if (prof_every)
        prof_report();
    if (prof_every || vu_native_mode == 2)
        native_report();
    if (vu_hle_mode)
        hle_report();
    if (wav_f)
        fclose(wav_f);
    return rc;
}
