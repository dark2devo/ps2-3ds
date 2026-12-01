/*
 * record.c -- what would reach the GS, per frame (vsync), for the GS
 * renderer: privileged register writes, DMA payloads of VIF0/VIF1/GIF, the
 * GIF packets (PATH3 from the GIF channel, PATH2 from VIF DIRECT) and FIFO
 * writes.
 *
 * <dump-dir>/frame_NNNNN.bin is a sequence of records, little endian:
 *     u32 kind; u32 a; u32 b; u32 len; u64 cycle; u8 data[len]; pad to 4
 *   kind 1 PRIV   a = GS register address (0x12000000 + off), data = u64
 *   kind 2 DMA    a = channel (0 VIF0, 1 VIF1, 2 GIF), data = the payload
 *                 quadwords as the channel delivered them (tags stripped,
 *                 VIF tag words with TTE are not repeated here)
 *   kind 3 GIF    a = PATH (2 = VIF1 DIRECT, 3 = GIF channel), data = GIF
 *                 packet bytes
 *   kind 4 FIFO   a = 0 VIF0, 1 VIF1, 2 GIF; data = one quadword
 *   kind 5 VSYNC  a = vsync number (the frame's first record)
 * <dump-dir>/index.txt: one line per frame file with the record counts.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"

static unsigned cnt[8];
static FILE *index_f;

void rt_rec(uint32_t kind, uint32_t a, uint32_t b, const void *data,
            uint32_t len)
{
    if (!rt.dump_dir)
        return;
    size_t need = 24 + ((len + 3) & ~3u);
    if (rt.rec_len + need > rt.rec_cap) {
        size_t cap = rt.rec_cap ? rt.rec_cap * 2 : 1 << 20;
        while (cap < rt.rec_len + need)
            cap *= 2;
        uint8_t *n = (uint8_t *)realloc(rt.rec, cap);
        if (!n)
            rt_fatal("recorder: out of memory\n");
        rt.rec = n;
        rt.rec_cap = cap;
    }
    uint8_t *p = rt.rec + rt.rec_len;
    uint32_t h[4] = { kind, a, b, len };
    uint64_t cy = rt_cycles;
    memcpy(p, h, 16);
    memcpy(p + 16, &cy, 8);
    if (len)
        memcpy(p + 24, data, len);
    memset(p + 24 + len, 0, need - 24 - len);
    rt.rec_len += need;
    if (kind < 8)
        cnt[kind]++;
}

void rt_rec_flush_frame(void)
{
    if (!rt.dump_dir)
        return;
    /* a frame that only holds its VSYNC marker is not written */
    if (rt.rec_len > 24 || (rt.rec_len && cnt[RT_REC_VSYNC] == 0)) {
        char path[1024];
        snprintf(path, sizeof path, "%s/frame_%05u.bin", rt.dump_dir,
                 rt.rec_frame);
        FILE *f = fopen(path, "wb");
        if (f) {
            fwrite(rt.rec, 1, rt.rec_len, f);
            fclose(f);
        }
        if (!index_f) {
            snprintf(path, sizeof path, "%s/index.txt", rt.dump_dir);
            index_f = fopen(path, "w");
            if (index_f)
                fprintf(index_f, "# file vsync bytes priv dma gif fifo "
                        "frame_steps\n");
        }
        if (index_f)
            fprintf(index_f, "frame_%05u.bin %u %zu %u %u %u %u %u\n",
                    rt.rec_frame, rt.rec_frame, rt.rec_len, cnt[RT_REC_PRIV],
                    cnt[RT_REC_DMA], cnt[RT_REC_GIF], cnt[RT_REC_FIFO],
                    rt.frame_steps);
    }
    rt.rec_len = 0;
    memset(cnt, 0, sizeof cnt);
    rt.rec_frame = rt.vsync_count;
}

void rt_rec_close(void)
{
    rt_rec_flush_frame();
    if (index_f) {
        fclose(index_f);
        index_f = NULL;
    }
}
