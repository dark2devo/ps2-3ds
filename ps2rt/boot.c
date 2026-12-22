/*
 * boot.c -- loading the ELF, logging, and ps2rt_run().
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "ps2rt.h"

/* ---- logging ------------------------------------------------------------- */

void rt_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    fflush(stdout);
}

void rt_trace(unsigned cat, const char *fmt, ...)
{
    if (!(rt.trace & cat))
        return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
}

#define UNIMPL_SLOTS 4096
static uint32_t unimpl_keys[UNIMPL_SLOTS];
static uint8_t unimpl_used[UNIMPL_SLOTS];

void rt_unimpl(uint32_t key, const char *fmt, ...)
{
    uint32_t h = (key * 2654435761u) >> 20;
    for (uint32_t i = 0; i < UNIMPL_SLOTS; i++) {
        uint32_t s = (h + i) & (UNIMPL_SLOTS - 1);
        if (unimpl_used[s] && unimpl_keys[s] == key)
            return;
        if (!unimpl_used[s]) {
            unimpl_used[s] = 1;
            unimpl_keys[s] = key;
            break;
        }
    }
    va_list ap;
    va_start(ap, fmt);
    fputs("UNIMPL ", stdout);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    fflush(stdout);
}

void rt_fatal(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("FATAL ", stdout);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    rt_log("at cycle %llu, vsync %u, frame steps %u\n",
           (unsigned long long)rt_cycles, rt.vsync_count, rt.frame_steps);
    rt_dump_threads();
    rt_rec_close();
    fflush(stdout);
    exit(rt.exit_code ? rt.exit_code : 1);
}

unsigned ps2rt_parse_trace(const char *s)
{
    static const struct { const char *n; unsigned b; } names[] = {
        {"syscalls", RT_T_SYSCALL}, {"syscall", RT_T_SYSCALL},
        {"rpc", RT_T_RPC}, {"dma", RT_T_DMA}, {"gs", RT_T_GS},
        {"irq", RT_T_IRQ}, {"thread", RT_T_THREAD}, {"threads", RT_T_THREAD},
        {"hw", RT_T_HW}, {"file", RT_T_FILE}, {"call", RT_T_CALL},
        {"all", ~0u},
    };
    unsigned bits = 0;
    while (s && *s) {
        size_t n = strcspn(s, ",");
        for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
            if (strlen(names[i].n) == n && !strncmp(s, names[i].n, n))
                bits |= names[i].b;
        s += n;
        if (*s == ',')
            s++;
    }
    return bits;
}

/* ---- probes: log entries of chosen functions --------------------------- */

int rt_probe;
static int probe_on;            /* --probe given */
static uint32_t probes[64];
static int nprobes, probe_all;
static uint64_t probe_from;     /* "...@VSYNC": log from that vsync on */

/* ---- the stall sampler (ps2rt_sample_begin/end, from a host thread) ----
 * While it runs every recompiled function entry (EE_FUNC_ENTRY, through
 * rt_probe) counts itself in a small table: the hottest functions of a
 * stretch in which the EE got nowhere. Off, it costs nothing beyond the
 * rt_probe test every entry already has. */
#define SAMP_N 256              /* power of two */
static struct { uint32_t addr, ra, n; } samp[SAMP_N];
static volatile int samp_on;
static uint32_t samp_total, samp_lost;
static uint64_t samp_cycles;
static uint32_t samp_vsync, samp_syscalls, samp_syncs;

static void samp_add(uint32_t addr, uint32_t ra)
{
    samp_total++;
    uint32_t h = (addr >> 2) * 2654435761u;
    for (int k = 0; k < 8; k++) {
        uint32_t i = (h >> 24 ^ (uint32_t)k) & (SAMP_N - 1);
        if (samp[i].addr == addr || !samp[i].n) {
            samp[i].addr = addr;
            samp[i].ra = ra;
            samp[i].n++;
            return;
        }
    }
    samp_lost++;
}

void ps2rt_sample_begin(void)
{
    memset(samp, 0, sizeof samp);
    samp_total = samp_lost = 0;
    samp_cycles = rt_cycles;
    samp_vsync = rt.vsync_count;
    samp_syscalls = rt.syscalls;
    samp_syncs = rt.gs_syncs;
    samp_on = 1;
    rt_probe = 1;
}

/* a guess at the current EE thread's callers: return addresses on its
 * stack (sched.c's backtrace, for any thread) */
void rt_backtrace_cur(void);

void ps2rt_sample_end(const char *what, unsigned ms_since_vsync, int stack)
{
    rt_probe = probe_on;
    samp_on = 0;
    RtThread *t = rt.cur;
    const EECtx *c = t ? &t->ctx : rt.poll_ctx;
    rt_log("stall: %s, %u ms since vsync %u (now %u): EE cycles +%llu, "
           "syscalls +%u (last %d at %08x), GS syncs +%u, function entries "
           "%u; thread %d%s, pc %08x ra %08x sp %08x\n", what,
           ms_since_vsync, samp_vsync, rt.vsync_count,
           (unsigned long long)(rt_cycles - samp_cycles),
           rt.syscalls - samp_syscalls, rt.last_syscall, rt.last_syscall_pc,
           rt.gs_syncs - samp_syncs, samp_total,
           t ? rt_thread_id(t) : 0, rt.in_irq ? " (irq)" : "",
           c ? c->pc : 0, c ? c->r[31].w[0] : 0, c ? c->r[29].w[0] : 0);
    /* the 8 most entered functions, with the return address one of the
     * entries had */
    for (int r = 0; r < 8; r++) {
        int b = -1;
        for (int i = 0; i < SAMP_N; i++)
            if (samp[i].n && (b < 0 || samp[i].n > samp[b].n))
                b = i;
        if (b < 0)
            break;
        rt_log("stall:   %08x x%u (ra %08x)\n", samp[b].addr, samp[b].n,
               samp[b].ra);
        samp[b].n = 0;
    }
    if (samp_lost)
        rt_log("stall:   (%u entries not counted: table full)\n", samp_lost);
    if (stack && t)
        rt_backtrace_cur();
}

void rt_func_entry(EECtx *ctx, uint32_t addr)
{
    if (samp_on)
        samp_add(addr, ctx->r[31].w[0]);
    if (!probe_on || rt.vsync_count < probe_from)
        return;
    if (!probe_all) {
        int i;
        for (i = 0; i < nprobes; i++)
            if (probes[i] == addr)
                break;
        if (i == nprobes)
            return;
    }
    rt_log("call %08x ra %08x a0 %08x a1 %08x a2 %08x thread %d%s vsync %u\n",
           addr, ctx->r[31].w[0], ctx->r[4].w[0], ctx->r[5].w[0],
           ctx->r[6].w[0], rt.cur ? rt_thread_id(rt.cur) : 0,
           rt.in_irq ? " (irq)" : "", rt.vsync_count);
}

void ps2rt_probe_all(void)
{
    probe_from = 0;
    rt_probe = probe_on = probe_all = 1;
}

static void parse_probes(const char *s)
{
    if (!s)
        return;
    rt_probe = probe_on = 1;
    if (strchr(s, '@'))
        probe_from = strtoull(strchr(s, '@') + 1, NULL, 0);
    if (!strncmp(s, "all", 3)) {
        probe_all = 1;
        return;
    }
    while (*s && nprobes < 64) {
        char *e;
        probes[nprobes++] = (uint32_t)strtoul(s, &e, 16);
        s = *e == ',' ? e + 1 : e;
        if (e == s && *s != ',')
            break;
    }
}

/* ---- ELF ------------------------------------------------------------------ */

static uint32_t rd32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint16_t rd16le(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static int load_elf(const char *path, uint32_t *entry)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        rt_log("cannot open %s\n", path);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = (uint8_t *)malloc((size_t)len);
    if (!buf || fread(buf, 1, (size_t)len, f) != (size_t)len) {
        fclose(f);
        free(buf);
        return -1;
    }
    fclose(f);
    if (len < 52 || memcmp(buf, "\x7f" "ELF", 4)) {
        free(buf);
        return -1;
    }
    *entry = rd32le(buf + 24);
    uint32_t phoff = rd32le(buf + 28);
    uint16_t phentsize = rd16le(buf + 42), phnum = rd16le(buf + 44);
    for (int i = 0; i < phnum; i++) {
        const uint8_t *ph = buf + phoff + (uint32_t)i * phentsize;
        if (rd32le(ph) != 1)
            continue;
        uint32_t off = rd32le(ph + 4), va = rd32le(ph + 8);
        uint32_t fsz = rd32le(ph + 16), msz = rd32le(ph + 20);
        va &= 0x1fffffffu;
        if (va + msz > EE_RAM_SIZE || off + fsz > (uint32_t)len) {
            free(buf);
            return -1;
        }
        memcpy(rt.ram + va, buf + off, fsz);
        memset(rt.ram + va + fsz, 0, msz - fsz);
        rt_log("ELF: segment %08x..%08x (%u bytes from file)\n", va, va + msz,
               fsz);
    }
    free(buf);
    return 0;
}

/* ---- run ------------------------------------------------------------------ */

int ps2rt_run(const Ps2rtConfig *cfg)
{
    char elf[1024];
    memset(&rt, 0, sizeof rt);
    rt.soft_next = ~0ull;
    rt.trace = cfg->trace;
    rt.disc_dir = cfg->disc_dir;
    rt.dump_dir = cfg->dump_dir;
    rt.max_frames = cfg->max_frames;
    rt.max_vsyncs = cfg->max_vsyncs;
    rt_cycles = 0;
    parse_probes(cfg->probe);
    rt_next_event = 0;
    /* padded: an access is tested by its base register (ee_ops.h) */
    rt.ram = (uint8_t *)calloc(1, EE_RAM_SIZE + 2 * EE_RAM_PAD);
    if (rt.ram)
        rt.ram += EE_RAM_PAD;
    rt.spr = (uint8_t *)calloc(1, EE_SPR_SIZE);
    rt.iop_ram = (uint8_t *)calloc(1, RT_IOP_RAM_SIZE);
    rt.on_frame = cfg->on_frame;
    rt.on_frame_user = cfg->on_frame_user;
    rt.pad_read = cfg->pad_read;
    rt.pad_user = cfg->pad_user;
    rt.clock = cfg->clock;
    rt.clock_hz = cfg->clock ? cfg->clock_hz : 0;
    rt.prof_detail = cfg->clock && cfg->prof_detail;
    if (rt.prof_detail && rt.clock_hz) {
        /* the GS thread's gaps between queue records by size (gsvu.c) */
        rt.prof_gap_t[0] = rt.clock_hz / 500000u;    /* 2 us */
        rt.prof_gap_t[1] = rt.clock_hz / 100000u;    /* 10 us */
        rt.prof_gap_t[2] = rt.clock_hz / 10000u;     /* 100 us */
    }
    rt.gs_thread = cfg->gs_thread;
    rt.q1_bytes = cfg->q1_bytes;
    rt.no_vif_cache = cfg->no_vif_cache;
    rt.no_vif_models = cfg->no_vif_models;
    rt.vu1_from = cfg->vu1_from;
    rt.no_vif_thread = cfg->no_vif_thread;
    rt.draw_hidden = cfg->draw_hidden;
    rt.q2_bytes = cfg->q2_bytes;
    rt.gs_stage_thread = cfg->gs_thread && cfg->gs_thread->start_gs &&
                         cfg->gs_stage_thread;
    rt.frameskip = cfg->frameskip;
    rt.step_fields = cfg->step_fields;
    rt.vram_end = cfg->vram_end;
    rt.wide = cfg->wide;
    rt.buttons3ds = cfg->buttons3ds;
    rt.cd_delay = cfg->cd_delay;
    if (!rt.ram || !rt.spr || !rt.iop_ram) {
        rt_log("out of memory\n");
        return 1;
    }
    if (cfg->elf_path)
        snprintf(elf, sizeof elf, "%s", cfg->elf_path);
    else
        snprintf(elf, sizeof elf, "%s/SLUS_209.40", cfg->disc_dir);
    uint32_t entry = 0;
    if (load_elf(elf, &entry) < 0) {
        rt_log("cannot load %s\n", elf);
        return 1;
    }
    rt_cd_init(cfg->disc_dir);
    rt_buttons_build();                 /* before the game's clock starts */
    rt_cd_thread_init();
    if (cfg->input_script && rt_pad_load_script(cfg->input_script) < 0)
        rt_log("cannot read input script %s\n", cfg->input_script);
    rt_hw_init();
    rt_gsvu_init();
    rt_kernel_init();
    rt_sif_init();
    rt_mc_init(cfg->memcard_dir);
    rt_sound_init();
    rt_sched_init();
    rt_thread_init_main();
    rt.threads[1].entry = entry;
    rt_log("boot: entry %08x\n", entry);
    rt_sched_run();
    rt_cd_thread_exit();
    rt_sound_close();
    rt_rec_close();
    rt_log("stopped: exit code %d, cycle %llu, vsync %u, frame steps %u, "
           "flips %u\n", rt.exit_code, (unsigned long long)rt_cycles,
           rt.vsync_count, rt.frame_steps, rt.flips);
    if (rt.frameskip)
        rt_log("frame skip: %u VU1 programs skipped\n", rt.vu_skipped);
    rt_dump_threads();
    return rt.exit_code;
}
