/*
 * main.c -- ygo_pc: the headless PC runner of the recompiled Yu-Gi-Oh! CMC.
 *
 *   ygo_pc --disc DIR [--elf FILE] [--frames N] [--vsyncs N]
 *          [--input SCRIPT] [--trace syscalls,rpc,dma,gs,irq,thread,hw,file]
 *          [--dump-dir DIR] [--probe HEXADDR,...|all]
 */
#include <fenv.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "ps2rt.h"
#include "gs.h"
#include "../../gs/tools/png_write.h"

/* each vsync: the displayed picture as a PNG when it changed */
static void on_frame(uint32_t vsync, void *user)
{
    static uint8_t rgba[GS_OUT_W * GS_OUT_H * 4];
    static uint64_t last_hash;
    const char *dir = (const char *)user;
    int w = 0, h = 0;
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

static void usage(void)
{
    fprintf(stderr,
            "usage: ygo_pc --disc DIR [--elf FILE] [--frames N] [--vsyncs N]\n"
            "              [--input SCRIPT] [--trace LIST] [--dump-dir DIR]\n"
            "              [--probe HEXADDR,...|all]\n"
            "  LIST: syscalls,rpc,dma,gs,irq,thread,hw,file,call,all\n");
    exit(64);
}

int main(int argc, char **argv)
{
    Ps2rtConfig cfg;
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
        else if (!strcmp(a, "--probe") && v) cfg.probe = argv[++i];
        else usage();
    }
    if (!cfg.disc_dir)
        usage();
    if (cfg.dump_dir) {
        mkdir(cfg.dump_dir, 0777);
        cfg.on_frame = on_frame;
        cfg.on_frame_user = (void *)cfg.dump_dir;
    }
    /* the EE FPU chops: round toward zero for all host float code */
    fesetround(FE_TOWARDZERO);
    return ps2rt_run(&cfg);
}
