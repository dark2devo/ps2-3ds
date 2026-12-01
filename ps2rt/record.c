/*
 * record.c -- the per-frame index of a run, for the GS renderer.
 *
 * The GS stream itself goes to <dump-dir>/gs.gsdump (gsvu.c, gs/gs_dump.h
 * format). <dump-dir>/index.txt gets one line per vsync that carried GIF
 * data or a flip: the vsync number, the game's frame steps so far, the
 * DISPFB flips so far and the GIF qwords received per path in that field.
 * The platform's on_frame callback runs at every vsync (the PC runner
 * writes the displayed picture as a PNG).
 */
#include <stdio.h>
#include "rt.h"

static FILE *index_f;
static uint32_t last_flips;

void rt_frame_end(void)
{
    unsigned q[4];
    rt_gs_frame_stats(q);
    if (rt.dump_dir && (q[1] || q[2] || q[3] || rt.flips != last_flips)) {
        if (!index_f) {
            char path[1024];
            snprintf(path, sizeof path, "%s/index.txt", rt.dump_dir);
            index_f = fopen(path, "w");
            if (index_f)
                fprintf(index_f, "# vsync frame_steps flips path1_qw "
                        "path2_qw path3_qw\n");
        }
        if (index_f)
            fprintf(index_f, "%u %u %u %u %u %u\n",
                    (unsigned)(rt.vsync_count - 1), (unsigned)rt.frame_steps,
                    (unsigned)rt.flips, q[1], q[2], q[3]);
    }
    last_flips = rt.flips;
    if (rt.on_frame)
        rt.on_frame(rt.vsync_count - 1, rt.on_frame_user);
}

void rt_rec_close(void)
{
    if (index_f) {
        fclose(index_f);
        index_f = NULL;
    }
    rt_gsvu_close();
}
