/*
 * snd_stretch.h -- the mixed sound made longer when the game is slow.
 *
 * ps2rt mixes one field of sound a vsync (sound_out.h). Below 60 vsyncs a
 * second that is less than the DSP plays, and the sound had a gap every few
 * fields. Here some of it is played twice instead, at the same pitch: the
 * play position jumps back by 10 to 30 ms, to where the sound goes on most
 * like it does now, cross-faded over 256 frames. With nothing owed the
 * sound passes unchanged, 256 frames (5 ms) late.
 *
 * Plain C without platform calls; one stream.
 */
#ifndef SND_STRETCH_H
#define SND_STRETCH_H

#include <stdint.h>
#include <string.h>

#define SS_FADE  256                    /* frames of a cross-fade */
#define SS_DMIN  480                    /* a jump back: 10 ms */
#define SS_DMAX  1440                   /* to 30 ms */
#define SS_HIST  3072                   /* frames kept before the position */
#define SS_IN    801                    /* the most frames of a call */
#define SS_OUT   (SS_IN + 2 * SS_DMAX)  /* the most it gives for them */

typedef struct SndStretch {
    int16_t h[2 * (SS_HIST + SS_FADE + SS_IN)];
    float owed;                         /* frames to be added */
    uint32_t jumps;
} SndStretch;

/* how alike the sound at a and at b goes on: n points, `step` frames apart */
static float ss_like(const int16_t *a, const int16_t *b, int n, int step)
{
    float c = 0.0f, e = 1.0f;
    int i;
    for (i = 0; i < n; i++, a += 2 * step, b += 2 * step) {
        float x = (float)(a[0] + a[1]), y = (float)(b[0] + b[1]);
        c += x * y;
        e += y * y;
    }
    return c > 0.0f ? c * c / e : 0.0f;
}

/* how far back to jump from p */
static int ss_back(const int16_t *p)
{
    int d, best = SS_DMAX / 2, at;
    float b = -1.0f, l;
    for (d = SS_DMIN; d <= SS_DMAX; d += 8)
        if ((l = ss_like(p, p - 2 * d, SS_FADE / 8, 8)) > b) {
            b = l;
            best = d;
        }
    at = best;
    b = -1.0f;
    for (d = at - 7; d <= at + 7; d++)
        if (d >= SS_DMIN && d <= SS_DMAX &&
                (l = ss_like(p, p - 2 * d, SS_FADE / 4, 4)) > b) {
            b = l;
            best = d;
        }
    return best;
}

/* n frames (at most SS_IN) in, the count written to out (room for SS_OUT)
 * back; `add` frames more are owed */
static uint32_t snd_stretch(SndStretch *s, const int16_t *in, uint32_t n, float add, int16_t *out)
{
    uint32_t p = SS_HIST, end = SS_HIST + n, o = 0;    /* h holds end + SS_FADE */
    int jumps = 0;
    memcpy(s->h + 2 * (SS_HIST + SS_FADE), in, 4u * n);
    s->owed += add;
    if (s->owed < 0.0f)
        s->owed = 0.0f;
    if (s->owed > 2.0f * SS_DMAX)
        s->owed = 2.0f * SS_DMAX;
    while (p < end) {
        uint32_t k = end - p;
        if (s->owed >= SS_DMAX / 2 && jumps < 2 && p >= SS_DMAX) {
            const int16_t *a = s->h + 2 * p, *b;
            int d = ss_back(a), i;
            b = a - 2 * d;
            for (i = 0; i < SS_FADE; i++, o++) {
                out[2 * o] = (int16_t)((a[2 * i] * (SS_FADE - i) + b[2 * i] * i) / SS_FADE);
                out[2 * o + 1] = (int16_t)((a[2 * i + 1] * (SS_FADE - i) + b[2 * i + 1] * i) / SS_FADE);
            }
            p += SS_FADE - (uint32_t)d;
            s->owed -= (float)d;
            s->jumps++;
            jumps++;
            continue;
        }
        memcpy(out + 2 * o, s->h + 2 * p, 4u * k);
        o += k;
        p = end;
    }
    memmove(s->h, s->h + 2 * n, 4u * (SS_HIST + SS_FADE));
    return o;
}

/* what is owed for a field of n frames: `pace` is the real time between
 * fields over a field's (a mean; 1: full speed), `queued` the frames the
 * DSP still has */
static float snd_owed(uint32_t n, float pace, uint32_t queued)
{
    float want = pace > 1.04f ? 3600.0f : 1600.0f, a = 0.0f;
    if (pace > 1.04f)
        a = (pace - 1.0f) * (float)n;
    if ((float)queued < want)
        a += (want - (float)queued) * 0.15f;
    else if (pace > 1.04f)
        a -= ((float)queued - want) * 0.15f;
    return a;
}

#endif
