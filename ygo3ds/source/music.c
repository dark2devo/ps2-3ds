// Yu-Gi-Oh! CMC: one looping D_AUDIO.BIN track through ndsp; see music.h.

#include "music.h"

#include <3ds.h>
#include <string.h>

#include "ygo_adpcm.h"

#define MUSIC_CHANNEL 0
#define NUM_WAVES     4
// 160 ADPCM blocks, about 0.1 s; four of them give the main loop about
// 0.3 s of slack.
#define WAVE_FRAMES   (YGO_BLOCK_FRAMES * 160)

static ndspWaveBuf s_wave[NUM_WAVES];
static int16_t*    s_pcm[NUM_WAVES];
static YgoAdpcm    s_dec;
static bool        s_ndsp, s_playing;

static void freeBuffers(void)
{
    int i;

    for (i = 0; i < NUM_WAVES; i++) {
        if (s_pcm[i]) linearFree(s_pcm[i]);
        s_pcm[i] = NULL;
    }
}

// Decodes into the wave buffer and queues it.
static void fill(int i)
{
    uint32_t n = ygoAdpcmDecode(&s_dec, s_pcm[i], WAVE_FRAMES, 1);

    if (!n) return;
    DSP_FlushDataCache(s_pcm[i], n * 4);
    memset(&s_wave[i], 0, sizeof s_wave[i]);
    s_wave[i].data_vaddr = s_pcm[i];
    s_wave[i].nsamples = n;
    ndspChnWaveBufAdd(MUSIC_CHANNEL, &s_wave[i]);
}

int musicStart(const uint8_t* data, uint32_t len)
{
    float mix[12];
    int   i;

    if (ygoAdpcmInit(&s_dec, data, len)) return -2;
    if (R_FAILED(ndspInit())) return -1;
    s_ndsp = true;
    for (i = 0; i < NUM_WAVES; i++) {
        s_pcm[i] = linearAlloc(WAVE_FRAMES * 4);
        if (!s_pcm[i]) {
            musicStop();
            return -2;
        }
    }
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(MUSIC_CHANNEL);
    ndspChnSetInterp(MUSIC_CHANNEL, NDSP_INTERP_LINEAR);
    ndspChnSetRate(MUSIC_CHANNEL, YGO_AUDIO_RATE);
    ndspChnSetFormat(MUSIC_CHANNEL, NDSP_FORMAT_STEREO_PCM16);
    memset(mix, 0, sizeof mix);
    mix[0] = mix[1] = 0.8f;  // front left, front right
    ndspChnSetMix(MUSIC_CHANNEL, mix);
    for (i = 0; i < NUM_WAVES; i++) fill(i);
    s_playing = true;
    return 0;
}

void musicUpdate(void)
{
    int i;

    if (!s_playing) return;
    for (i = 0; i < NUM_WAVES; i++)
        if (s_wave[i].status == NDSP_WBUF_DONE) fill(i);
}

void musicStop(void)
{
    if (s_ndsp) {
        ndspChnWaveBufClear(MUSIC_CHANNEL);
        ndspExit();
        s_ndsp = false;
    }
    s_playing = false;
    freeBuffers();
}
