/*
 * spu2.c -- the software SPU2 of spu2.h.
 */
#include <string.h>
#include "spu2.h"

static const int coef[5][2] = {
    {0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}
};

void spu2_decode_block(const uint8_t *blk, int16_t out[28], int32_t *ps1,
                       int32_t *ps2)
{
    int shift = blk[0] & 15, filt = blk[0] >> 4;
    int32_t s1 = *ps1, s2 = *ps2;
    if (filt > 4)
        filt = 0;
    if (shift > 12)
        shift = 9;
    for (int i = 0; i < 28; i++) {
        int nib = (blk[2 + i / 2] >> ((i & 1) * 4)) & 15;
        int32_t s = (int32_t)(int16_t)(uint16_t)(nib << 12) >> shift;
        s += (s1 * coef[filt][0] + s2 * coef[filt][1] + 32) >> 6;
        if (s > 32767)
            s = 32767;
        else if (s < -32768)
            s = -32768;
        out[i] = (int16_t)s;
        s2 = s1;
        s1 = s;
    }
    *ps1 = s1;
    *ps2 = s2;
}

void spu2_reset(Spu2 *s)
{
    memset(s, 0, sizeof *s);
    for (int c = 0; c < 2; c++) {
        s->mvoll[c] = s->mvolr[c] = 0x3fff;
    }
}

/* decode the block at nax (or from the source); 0 = the voice stops */
static int load_block(Spu2 *s, Spu2Voice *v)
{
    uint8_t blk[16];
    if (v->src) {
        if (!v->src(v, blk))
            return 0;
        v->flags = 0;
    } else {
        v->nax &= SPU2_RAM_SIZE - 16;
        memcpy(blk, s->ram + v->nax, 16);
        v->flags = blk[1];
        if (v->flags & 4)
            v->lsa = v->nax;
    }
    spu2_decode_block(blk, v->dec, &v->s1, &v->s2);
    v->dpos = 0;
    return 1;
}

void spu2_key_on(Spu2 *s, int core, int voice)
{
    Spu2Voice *v = &s->v[core][voice];
    v->nax = v->ssa;
    v->counter = 0;
    v->s1 = v->s2 = 0;
    v->cur = v->old = 0;
    v->env = 0;
    v->env_cnt = 0;
    v->phase = ENV_ATTACK;
    v->age = ++s->age;
    s->endx[core] &= ~(1u << voice);
    if (!load_block(s, v))
        v->phase = ENV_OFF;
}

void spu2_key_off(Spu2 *s, int core, int voice)
{
    Spu2Voice *v = &s->v[core][voice];
    if (v->phase != ENV_OFF) {
        v->phase = ENV_RELEASE;
        v->env_cnt = 0;
    }
}

int spu2_voice_active(const Spu2Voice *v)
{
    return v->phase != ENV_OFF;
}

/* one envelope step (SPU2 rules, one tick per 48 kHz sample) */
static void env_tick(Spu2Voice *v)
{
    int rate, expo, dec;
    switch (v->phase) {
    case ENV_ATTACK:
        rate = (v->adsr1 >> 8) & 0x7f; expo = v->adsr1 >> 15; dec = 0;
        break;
    case ENV_DECAY:
        rate = ((v->adsr1 >> 4) & 15) << 2; expo = 1; dec = 1;
        break;
    case ENV_SUSTAIN:
        rate = (v->adsr2 >> 6) & 0x7f; expo = v->adsr2 >> 15;
        dec = (v->adsr2 >> 14) & 1;
        break;
    case ENV_RELEASE:
        rate = (v->adsr2 & 0x1f) << 2; expo = (v->adsr2 >> 5) & 1; dec = 1;
        break;
    default:
        return;
    }
    if (rate == 0x7f && v->phase == ENV_SUSTAIN)
        return;                         /* "never": the level holds */
    int shift = rate >> 2;
    int32_t step = dec ? -8 + (rate & 3) : 7 - (rate & 3);
    uint32_t cycles = 1u << (shift > 11 ? (shift - 11 > 30 ? 30 : shift - 11)
                                        : 0);
    if (shift < 11)
        step <<= 11 - shift;
    if (expo && !dec && v->env > 0x6000)
        cycles *= 4;
    if (expo && dec)
        step = step * v->env >> 15;
    if (++v->env_cnt >= cycles) {
        v->env_cnt = 0;
        v->env += step;
        if (v->env > 0x7fff)
            v->env = 0x7fff;
        if (v->env < 0)
            v->env = 0;
    }
    switch (v->phase) {
    case ENV_ATTACK:
        if (v->env >= 0x7fff) {
            v->phase = ENV_DECAY;
            v->env_cnt = 0;
        }
        break;
    case ENV_DECAY:
        if (v->env <= (((v->adsr1 & 15) + 1) << 11)) {
            v->phase = ENV_SUSTAIN;
            v->env_cnt = 0;
        }
        break;
    case ENV_RELEASE:
        if (v->env == 0)
            v->phase = ENV_OFF;
        break;
    }
}

static int32_t fixed_vol(int16_t r)
{
    if (r & 0x8000)                     /* sweep: take the full level */
        return 0x3fff;
    return (int32_t)(int16_t)((uint16_t)r << 1) >> 1;   /* 15-bit signed */
}

/* advance to the next sample; 0 = the voice ended */
static int next_sample(Spu2 *s, int core, int idx, Spu2Voice *v)
{
    v->old = v->cur;
    v->cur = v->dec[v->dpos++];
    if (v->dpos < 28)
        return 1;
    if (!v->src) {
        if (v->flags & 1) {
            s->endx[core] |= 1u << idx;
            v->nax = v->lsa;
            if (!(v->flags & 2)) {
                v->phase = ENV_OFF;
                v->env = 0;
                return 0;
            }
        } else {
            v->nax += 16;
        }
    }
    if (!load_block(s, v)) {
        s->endx[core] |= 1u << idx;
        v->phase = ENV_OFF;
        v->env = 0;
        return 0;
    }
    return 1;
}

/*
 * Voice by voice over a block of frames (the sums are of integers, and a
 * voice's samples touch only its own state, the end flags, ORed in, and
 * SPU2 RAM, which nothing writes during a mix: the same output as frame by
 * frame). Frame by frame it went over the 48 voices for every frame,
 * silent ones too, and made each volume again for every sample: ~6 % of
 * the main thread in Area 1.
 */
#define MIX_BLOCK 256u
void spu2_mix(Spu2 *s, int16_t *out, uint32_t frames)
{
    static int32_t acc[2][2][MIX_BLOCK];
    while (frames) {
        uint32_t n = frames < MIX_BLOCK ? frames : MIX_BLOCK;
        memset(acc, 0, sizeof acc);
        for (int c = 0; c < 2; c++)
            for (int i = 0; i < SPU2_VOICES; i++) {
                Spu2Voice *v = &s->v[c][i];
                if (v->phase == ENV_OFF)
                    continue;
                uint32_t p = v->pitch > 0x3fff ? 0x3fff : v->pitch;
                int32_t vl = fixed_vol(v->voll), vr = fixed_vol(v->volr);
                int32_t *al = acc[c][0], *ar = acc[c][1];
                for (uint32_t f = 0; f < n; f++) {
                    if (v->phase == ENV_OFF)
                        break;
                    v->counter += p;
                    int alive = 1;
                    while (v->counter >= 0x1000 && alive) {
                        v->counter -= 0x1000;
                        alive = next_sample(s, c, i, v);
                    }
                    if (!alive)
                        break;
                    int32_t smp = v->old + (((int32_t)v->cur - v->old) *
                                            (int32_t)v->counter >> 12);
                    env_tick(v);
                    smp = smp * v->env >> 15;
                    al[f] += smp * vl >> 14;
                    ar[f] += smp * vr >> 14;
                }
            }
        /* core 0 feeds core 1's input; core 1's MVOL is the output */
        int32_t m0l = fixed_vol(s->mvoll[0]), m0r = fixed_vol(s->mvolr[0]);
        int32_t m1l = fixed_vol(s->mvoll[1]), m1r = fixed_vol(s->mvolr[1]);
        for (uint32_t f = 0; f < n; f++) {
            int32_t l = (acc[0][0][f] * m0l >> 14) + acc[1][0][f];
            int32_t r = (acc[0][1][f] * m0r >> 14) + acc[1][1][f];
            l = l * m1l >> 14;
            r = r * m1r >> 14;
            out[2 * f] = (int16_t)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
            out[2 * f + 1] = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 :
                                       r);
        }
        out += 2 * n;
        frames -= n;
    }
}
