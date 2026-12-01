// Yu-Gi-Oh! CMC: one looping D_AUDIO.BIN track through ndsp.
//
// The track's ADPCM bytes stay in memory; ygo_adpcm.c decodes them a wave
// buffer at a time as musicUpdate() (called once a frame from the main
// loop) finds buffers the DSP has finished with.
#ifndef MUSIC_H
#define MUSIC_H

#include <stdint.h>

// Starts ndsp and the track (data stays the caller's until musicStop()).
// Returns 0 on success; -1 when ndspInit fails (no DSP firmware, so the
// app runs silent), -2 for bad data or no memory.
int  musicStart(const uint8_t* data, uint32_t len);
void musicUpdate(void);
void musicStop(void);

#endif
