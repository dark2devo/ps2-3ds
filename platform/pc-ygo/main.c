/*
 * main.c -- ygo_pc: the headless PC runner of the recompiled Yu-Gi-Oh! CMC.
 *
 *   ygo_pc --disc DIR [--elf FILE] [--frames N] [--vsyncs N]
 *          [--input SCRIPT] [--trace syscalls,rpc,dma,gs,irq,thread,hw,file]
 *          [--dump-dir DIR]
 */
#include <fenv.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "ps2rt.h"

static void usage(void)
{
    fprintf(stderr,
            "usage: ygo_pc --disc DIR [--elf FILE] [--frames N] [--vsyncs N]\n"
            "              [--input SCRIPT] [--trace LIST] [--dump-dir DIR]\n"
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
        else usage();
    }
    if (!cfg.disc_dir)
        usage();
    if (cfg.dump_dir)
        mkdir(cfg.dump_dir, 0777);
    /* the EE FPU chops: round toward zero for all host float code */
    fesetround(FE_TOWARDZERO);
    return ps2rt_run(&cfg);
}
