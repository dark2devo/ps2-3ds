// Yu-Gi-Oh! CMC: D_AUDIO.BIN music decoder. A port of tools/ygo_audio.py;
// see ygo_adpcm.h.

#include "ygo_adpcm.h"

#include <string.h>

#define INTERLEAVE 16
#define BLOCK      (2 * INTERLEAVE)

static const int kCoef[5][2] = {
    {0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60},
};

int ygoAdpcmInit(YgoAdpcm* s, const uint8_t* data, uint32_t len)
{
    uint32_t n = len, all, i;
    int      haveStart = 0, haveEnd = 0;

    memset(s, 0, sizeof *s);
    s->data = data;
    // ygo_audio.trim(): drop all-zero 16-byte frames at the end.
    while (n >= 16) {
        uint32_t k;

        for (k = n - 16; k < n && !data[k]; k++)
            ;
        if (k < n) break;
        n -= 16;
    }
    s->blocks = n / BLOCK;
    if (!s->blocks) return -1;

    // ygo_audio.loop_points(): over the untrimmed data's left frames.
    all = len / BLOCK;
    for (i = 0; i < all; i++) {
        uint8_t fl = data[i * BLOCK + 1];

        if ((fl & 4) && !haveStart) {
            s->loopBlock = i;
            haveStart = 1;
        }
        if (fl & 1) {
            s->endBlock = i + 1;
            haveEnd = 1;
            break;
        }
    }
    if (!haveEnd || s->endBlock > s->blocks) s->endBlock = s->blocks;
    s->hasLoop = haveStart && s->loopBlock < s->endBlock;
    if (!s->hasLoop) s->loopBlock = 0;
    return 0;
}

// ygo_audio.decode_mono() for one 16-byte frame, writing every other
// int16 (stride 2) so the two channels interleave.
static void decodeFrame(const uint8_t* f, int* hist, int16_t* out)
{
    int shift = f[0] & 15;
    int filt = f[0] >> 4;
    int s1 = hist[0], s2 = hist[1];
    int c1, c2, i;

    if (filt > 4) filt = 0;
    if (shift > 12) shift = 9;
    c1 = kCoef[filt][0];
    c2 = kCoef[filt][1];
    for (i = 2; i < 16; i++) {
        int nibs[2] = {f[i] & 15, f[i] >> 4};
        int j;

        for (j = 0; j < 2; j++) {
            int nib = nibs[j], v;

            if (nib >= 8) nib -= 16;
            v = (nib * 4096) >> shift;
            v += (s1 * c1 + s2 * c2 + 32) >> 6;
            if (v > 32767) v = 32767;
            else if (v < -32768) v = -32768;
            *out = (int16_t)v;
            out += 2;
            s2 = s1;
            s1 = v;
        }
    }
    hist[0] = s1;
    hist[1] = s2;
}

uint32_t ygoAdpcmDecode(YgoAdpcm* s, int16_t* out, uint32_t maxFrames,
                        int loop)
{
    uint32_t done = 0;

    while (done + YGO_BLOCK_FRAMES <= maxFrames) {
        const uint8_t* blk;

        if (s->pos >= s->endBlock) {
            if (!loop) break;
            s->pos = s->loopBlock;
            if (!s->hasLoop) memset(s->hist, 0, sizeof s->hist);
        }
        blk = s->data + (size_t)s->pos * BLOCK;
        decodeFrame(blk, s->hist[0], out + 2 * done);
        decodeFrame(blk + INTERLEAVE, s->hist[1], out + 2 * done + 1);
        s->pos++;
        done += YGO_BLOCK_FRAMES;
    }
    return done;
}
