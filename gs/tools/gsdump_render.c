/* gsdump_render.c -- replay a GS stream dump (gs/gs_dump.h) and write the
 * displayed picture of each field as a PNG.
 *
 *   gsdump_render DUMP OUTDIR [--frames A-B] [--weave] [--final] [--vram FILE]
 *
 * Writes OUTDIR/frame_NNNNN.png at every GSDUMP_VSYNC record (only the
 * range given by --frames), and at the end of the stream when it has no
 * VSYNC record or with --final. --vram writes the 4 MB local memory at the
 * end (for offline inspection). Prints timing: the GS work per frame.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../gs.h"
#include "../gs_dump.h"
#include "png_write.h"

static uint8_t pic[GS_OUT_W * GS_OUT_H * 4];

static void shot(const char *dir, int frame)
{
    char path[1024];
    int w, h;
    gs_readback_display(pic, &w, &h);
    snprintf(path, sizeof path, "%s/frame_%05d.png", dir, frame);
    if (png_write_rgba(path, pic, w, h)) fprintf(stderr, "cannot write %s\n", path);
    else printf("%s\n", path);
}

int main(int argc, char **argv)
{
    const char *in = NULL, *dir = NULL, *vram = NULL;
    int first = 0, last = 1 << 30, final = 0, frame = 0, vsyncs = 0, i;
    FILE *f;
    gsdump_rec r;
    uint8_t *buf = NULL;
    size_t cap = 0;
    int rc;
    clock_t t0;
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
            if (sscanf(argv[++i], "%d-%d", &first, &last) == 1) last = first;
        } else if (!strcmp(argv[i], "--weave")) gs_set_deinterlace(1);
        else if (!strcmp(argv[i], "--final")) final = 1;
        else if (!strcmp(argv[i], "--vram") && i + 1 < argc) vram = argv[++i];
        else if (!in) in = argv[i];
        else if (!dir) dir = argv[i];
    }
    if (!in || !dir) {
        fprintf(stderr, "usage: gsdump_render DUMP OUTDIR [--frames A-B] [--weave] [--final] [--vram FILE]\n");
        return 2;
    }
    f = fopen(in, "rb");
    if (!f || gsdump_check_header(f)) { fprintf(stderr, "%s: not a GS dump\n", in); return 1; }
    gs_init();
    t0 = clock();
    while ((rc = gsdump_read(f, &r, &buf, &cap)) == 1) {
        switch (r.type) {
        case GSDUMP_PRIV:
            if (r.len >= 16) gs_write_priv(gsdump_get32(buf), gsdump_get64(buf + 8));
            break;
        case GSDUMP_REG:
            if (r.len >= 16) gs_write_reg((int)gsdump_get32(buf), gsdump_get64(buf + 8));
            break;
        case GSDUMP_GIF: {
            /* copy to an aligned qword array */
            size_t n = r.len / 16;
            gs_u128 *q = (gs_u128 *)malloc(n * sizeof *q + 1);
            size_t k;
            for (k = 0; k < n; k++) {
                q[k].lo = gsdump_get64(buf + k * 16);
                q[k].hi = gsdump_get64(buf + k * 16 + 8);
            }
            gs_gif_transfer(r.path ? r.path : 3, q, n);
            free(q);
            break;
        }
        case GSDUMP_VSYNC:
            vsyncs++;
            if (frame >= first && frame <= last) shot(dir, frame);
            frame++;
            gs_vsync();
            break;
        case GSDUMP_VRAM:
            if (r.len == GS_VRAM_SIZE) memcpy(gs_vram(), buf, GS_VRAM_SIZE);
            break;
        default:
            break;
        }
    }
    if (rc < 0) fprintf(stderr, "%s: truncated record\n", in);
    if (!vsyncs || final) shot(dir, frame);
    {
        double s = (double)(clock() - t0) / CLOCKS_PER_SEC;
        const gs_stats *st = gs_get_stats();
        printf("%d field(s), %llu prims, %llu pixels, %llu qwords, %.3f s (%.2f ms/field)\n",
               vsyncs, (unsigned long long)st->prims, (unsigned long long)st->pixels,
               (unsigned long long)st->qwords, s, vsyncs ? s * 1000.0 / vsyncs : s * 1000.0);
    }
    if (vram) {
        FILE *o = fopen(vram, "wb");
        if (o) { fwrite(gs_vram(), 1, GS_VRAM_SIZE, o); fclose(o); }
    }
    fclose(f);
    free(buf);
    return 0;
}
