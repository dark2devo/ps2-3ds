/*
 * ps2rt.h -- the EE HLE runtime's public interface (for the platform layer).
 */
#ifndef PS2RT_H
#define PS2RT_H

#include <stdint.h>

/* host threads for the GS side (Ps2rtConfig.gs_thread), from the platform */
typedef struct Ps2rtThreadOps {
    /* run fn(arg) on a second host thread (on its own core, with the same
     * FPU mode as the caller's); 0 on success */
    int   (*start)(void (*fn)(void *arg), void *arg);
    void  (*join)(void);
    /* auto-reset events: a signal with nobody waiting is kept for the
     * next wait */
    void *(*event_new)(void);
    void  (*event_signal)(void *ev);
    void  (*event_wait)(void *ev);
    /* optional (both or neither): a third host thread for the GS stage
     * (the GIF, the GS model, the platform's GS back end), below the
     * second one's priority if they share a core; NULL: the GS stage runs
     * on the calling thread inside its waits */
    int   (*start_gs)(void (*fn)(void *arg), void *arg);
    void  (*join_gs)(void);
    /* optional: a host thread for the sound mixer (sound.c), never
     * joined; NULL: the SPU2 is mixed on the EE's thread, in step with
     * the EE's time (deterministic) */
    int   (*start_snd)(void (*fn)(void *arg), void *arg);
    /* optional (both or neither): a host thread for the disc reads
     * (cdvd.c); fn returns when the run ends. NULL, or start_io refusing:
     * sceCdRead reads on the EE's thread (deterministic) */
    int   (*start_io)(void (*fn)(void *arg), void *arg);
    void  (*join_io)(void);
} Ps2rtThreadOps;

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
    /* live pad input, or NULL: called each vblank. buttons in the input
     * script's bits (1 = pressed, ORed with the script), sticks 0..255 with
     * 0x80 centred in the pad data's order: right x, right y, left x, left y */
    void      (*pad_read)(uint16_t *buttons, uint8_t sticks[4], void *user);
    void       *pad_user;
    /* a monotonic host clock (any unit), or NULL: with it the runtime adds
     * up the time of the SPU2 mixer and, threaded, of the waits on either
     * side (rt.prof_*); with prof_detail also of VU programs and GS work
     * (two clock reads per VU program, GIF transfer and XGKICK) */
    uint64_t  (*clock)(void);
    uint64_t    clock_hz;       /* its ticks per second (0: unknown; the
                                 * disc and memory-card I/O is then not
                                 * timed) */
    int         prof_detail;
    /* NULL: everything on the calling thread (serial, the default). Else
     * VIF1, VU1, the GIF and the GS model run on a second thread fed
     * through a queue; the EE waits for it only where it could see the
     * difference (gsvu.c, docs/ygo/threads.md) */
    const Ps2rtThreadOps *gs_thread;
    /* with gs_thread: 1 runs the GS stage on a thread of its own
     * (gs_thread->start_gs), 0 on the calling thread in its waits */
    int         gs_stage_thread;
    /* the queues to the VU and the GS thread, bytes (a power of two, 256 KB
     * to 4 MB; else the defaults, gsvu.c) */
    uint32_t    q1_bytes, q2_bytes;
    int         draw_hidden;    /* 1: draw camera views no one sees (hle_view.c) */
    int         no_vif_thread;  /* 1: VIF1 parsed on the EE thread (gsvu.c) */
    int         no_vif_models;  /* 1: model batches run their VU1 program */
    uint32_t    vu1_from;       /* a test's way to a late scene: VU1 programs
                                 * that only draw are not run before this vsync */
    int         no_vif_cache;   /* 1: VIF1 parses model data each time (gsvu.c) */
    /* 1: draw every second picture only (docs/ygo/perf.md, "Frame skip"):
     * VU1 programs that never wrote SIGNAL, FINISH or LABEL are not run
     * in every second game frame (flip to flip), whose pictures the
     * platform does not show (ps2rt_frame_shown); the EE sees nothing of
     * it */
    int         frameskip;
    /* at least this many vsyncs from one game frame to the next (0: the
     * game's own two). The game moves by the time it measures, up to 50 ms
     * a frame: with 3 it draws 20 pictures a second at its full speed, a
     * third less work (docs/ygo/perf.md, "Three fields a frame"). Also
     * rt.step_fields, changed as the game runs */
    uint32_t    step_fields;
    /* where the game's texture area in the GS's memory ends, in blocks of
     * 256 bytes (hle_draw.c, "More room for textures"): up to 0x8000;
     * 0: 0x4000, as on the PS2 */
    uint32_t    vram_end;
    /* the camera views' width over their 4:3 one (hle_view.c, "A wider
     * view"): 1.25 for a 5:3 screen; 0: as the game has it. The picture
     * then shows 3D squeezed by that much; the platform widens it */
    float       wide;
    /* a test of late disc data: without a disc thread, sceCdRead's data
     * arrives this many EE cycles a sector after the call (0: at once) */
    uint32_t    cd_delay;
    /* the face buttons' pictures redrawn with the 3DS's letters as D_SYS
     * is read (buttons.c): CROSS A, CIRCLE B, TRIANGLE X, SQUARE Y */
    int         buttons3ds;
} Ps2rtConfig;

/* "syscalls,rpc,dma,gs,irq,thread,hw,file,all" -> trace bits */
unsigned ps2rt_parse_trace(const char *s);
/* boot the ELF and run; returns the exit code */
int ps2rt_run(const Ps2rtConfig *cfg);

/* the GS side from the platform (in on_frame, say); in serial mode both
 * act at once. ps2rt_gs_sync waits until the GS side has done all the work
 * queued so far (before the platform reads the GS model); ps2rt_gs_call
 * runs fn(a copy of data) on the GS side after that work (the present,
 * which belongs to the thread that draws) */
void ps2rt_gs_sync(void);
/* with the GS stage on its own thread: waits until it is at most n vsyncs
 * behind the EE */
void ps2rt_gs_ahead(uint32_t n);
/* the platform is about to show a new picture (once per game frame): 0 if
 * it should not, with frameskip on (the frame on display had VU1 work
 * skipped; the previous picture stays). Always 1 with frameskip off. */
int ps2rt_frame_shown(void);
void ps2rt_gs_call(void (*fn)(void *data), const void *data, uint32_t len);
/* the battle's cursor to a square, if the player may move it now */
void ps2rt_cursor_jump(int col, int row);
/* a battle's choice (hle_view.c): its controller, 0 none; its cursor put
 * on a line; its lines' labels (dim: not to be had; pic: the line's word
 * picture on the battle's sheet, D_SYS.BIN 12, 0 text), a question above
 * them, the lines (0 not known yet), from the sprites made since about
 * the vsync it opened */
#define PS2RT_LABEL 40
uint32_t ps2rt_choice(void);
void ps2rt_choice_goto(uint32_t c, int line);
uint32_t ps2rt_place_list(void);
/* the monster under the cursor in Build Unit, the Collection, the Shop and
 * Select Enemy, as a word of the game's monsters owned; 0 none */
uint32_t ps2rt_card_word(void);
int ps2rt_in_battle(void);
int ps2rt_menu_labels(uint32_t since, char (*lab)[PS2RT_LABEL], uint8_t *dim, uint16_t *pic, int max,
                      char *q, int qcap);
/* a message box (a battle's talk, a turn's) or a scene's dialog is up */
int ps2rt_dialog_up(void);
int ps2rt_banner_up(void);
/* the OK? box (an attack's) is up: its cursor's line (0 YES, 1 NO) and its
 * question ("Attack OK?") */
int ps2rt_okbox(int *cur, char *q, int qcap);           /* the turn's banner ("Player Turn") */
/* the game listens to the battle's cursor now (no menu, the player's turn) */
int ps2rt_cursor_live(void);
/* cdvd.c, after a read of len bytes at off of a disc file (buttons.c) */
void rt_buttons_build(void);         /* buttons.c: at boot, before the game's clock */
void rt_buttons_patch(const char *name, const char *host, uint32_t off, uint8_t *dst, uint32_t len);

/* the stall sampler, for a platform watchdog thread: between begin and
 * end every recompiled function entry counts itself; end logs "stall:"
 * lines -- what (the caller's words), the EE's progress since begin
 * (cycles, syscalls and the last one, GS syncs, function entries), the
 * running EE thread's pc/ra/sp, the 8 most entered functions with a
 * caller each, and with stack != 0 return addresses on the thread's
 * stack. Free when not sampling. */
/* from now on as with probe "all" */
void ps2rt_probe_all(void);
void ps2rt_sample_begin(void);
void ps2rt_sample_end(const char *what, unsigned ms_since_vsync, int stack);

#endif
