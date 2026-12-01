/*
 * sound_out.h -- where the runtime's mixed sound goes (platform side).
 *
 * ps2rt mixes the native sound driver (sound.c on the software SPU2 of
 * spu2.c) in lockstep with virtual time: at every vblank it hands the
 * platform exactly the 48 kHz stereo frames of that field -- 800 or 801
 * (48000 / 59.94 = 800.8, carried exactly, from EE cycles), interleaved
 * L,R s16. Nothing depends on the host clock, so a run's audio is as
 * deterministic as its pictures.
 *
 * The platform registers one sink before ps2rt_run():
 *   PC runner  -- --wav FILE appends the frames to a WAV file;
 *   3DS        -- copy them into ndsp wave buffers (one 48 kHz stereo
 *                 PCM16 channel; queue ~3 fields ahead and drop/repeat a
 *                 field if the host drifts).
 * Without a sink the frames are mixed and dropped (the driver state, and
 * so the game's view of it, is identical either way).
 */
#ifndef PS2RT_SOUND_OUT_H
#define PS2RT_SOUND_OUT_H

#include <stdint.h>

#define SND_OUT_RATE 48000

typedef void (*SndOutSink)(const int16_t *lr, uint32_t frames, void *user);

void snd_out_set_sink(SndOutSink sink, void *user);

#endif
