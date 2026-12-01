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
    rt.trace = cfg->trace;
    rt.disc_dir = cfg->disc_dir;
    rt.dump_dir = cfg->dump_dir;
    rt.max_frames = cfg->max_frames;
    rt.max_vsyncs = cfg->max_vsyncs;
    rt_cycles = 0;
    rt_next_event = 0;
    rt.ram = (uint8_t *)calloc(1, EE_RAM_SIZE);
    rt.spr = (uint8_t *)calloc(1, EE_SPR_SIZE);
    rt.vu0mem = (uint8_t *)calloc(1, 0x1000);
    rt.vu0code = (uint8_t *)calloc(1, 0x1000);
    rt.vu1mem = (uint8_t *)calloc(1, 0x4000);
    rt.vu1code = (uint8_t *)calloc(1, 0x4000);
    rt.iop_ram = (uint8_t *)calloc(1, RT_IOP_RAM_SIZE);
    if (!rt.ram || !rt.spr || !rt.vu0mem || !rt.vu0code || !rt.vu1mem ||
        !rt.vu1code || !rt.iop_ram) {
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
    if (cfg->input_script && rt_pad_load_script(cfg->input_script) < 0)
        rt_log("cannot read input script %s\n", cfg->input_script);
    rt_hw_init();
    rt_kernel_init();
    rt_sif_init();
    rt_sched_init();
    rt_thread_init_main();
    rt.threads[1].entry = entry;
    rt_log("boot: entry %08x\n", entry);
    rt_sched_run();
    rt_rec_close();
    rt_log("stopped: exit code %d, cycle %llu, vsync %u, frame steps %u, "
           "flips %u\n", rt.exit_code, (unsigned long long)rt_cycles,
           rt.vsync_count, rt.frame_steps, rt.flips);
    rt_dump_threads();
    return rt.exit_code;
}
