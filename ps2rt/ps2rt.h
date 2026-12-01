/*
 * ps2rt.h -- the EE HLE runtime's public interface (for the platform layer).
 */
#ifndef PS2RT_H
#define PS2RT_H

#include <stdint.h>

typedef struct Ps2rtConfig {
    const char *disc_dir;       /* the extracted disc (SLUS_209.40 ...) */
    const char *elf_path;       /* default: disc_dir/SLUS_209.40 */
    const char *dump_dir;       /* per-frame GS dumps, or NULL */
    const char *input_script;   /* pad input script, or NULL */
    unsigned    trace;          /* RT_T_* bits */
    uint32_t    max_frames;     /* stop after this many game frame steps */
    uint64_t    max_vsyncs;     /* and/or vsyncs (0 = no limit) */
    void      (*on_frame)(uint32_t vsync, void *user);  /* each vblank */
    void       *on_frame_user;
    const char *probe;          /* "ADDR,ADDR..." or "all": log entries */
    const char *memcard_dir;    /* host directory of the card in slot 1
                                 * (created if missing), NULL: no card */
} Ps2rtConfig;

/* "syscalls,rpc,dma,gs,irq,thread,hw,file,all" -> trace bits */
unsigned ps2rt_parse_trace(const char *s);
/* boot the ELF and run; returns the exit code */
int ps2rt_run(const Ps2rtConfig *cfg);

#endif
