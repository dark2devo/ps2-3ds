// Yu-Gi-Oh! CMC: D_AUDIO.BIN music, streamed. A port of
// tools/ygo_audio.py's decoder (see docs/ygo/formats.md):
//
//   * stereo PS-ADPCM (SPU2), 16-byte frames of 28 samples;
//   * the channels interleave every 16 bytes, left first, so one 32-byte
//     "block" is 28 stereo sample frames;
//   * 44100 Hz;
//   * the left frame flagged 4 (6 on disc) is the loop start, the left
//     frame flagged 1 (3 on disc) the last one played;
//   * the zero frames after the last non-zero one are padding (trimmed).
//
// Plain C: tools/ygo_c_check.py builds it on the host and compares its
// output with ygo_audio.decode().
#ifndef YGO_ADPCM_H
#define YGO_ADPCM_H

#include <stdint.h>

#define YGO_AUDIO_RATE 44100
#define YGO_BLOCK_FRAMES 28

typedef struct {
    const uint8_t* data;
    uint32_t       blocks;     // whole 32-byte blocks after the trim
    uint32_t       loopBlock;  // where playback resumes at the end
    uint32_t       endBlock;   // one past the last block played
    int            hasLoop;    // a loop-start flag was found
    uint32_t       pos;        // next block
    int            hist[2][2]; // per channel: s1, s2
} YgoAdpcm;

// Sets up the stream over a whole D_AUDIO entry (the bytes stay the
// caller's). Returns 0 on success, -1 if there is not one block of data.
int ygoAdpcmInit(YgoAdpcm* s, const uint8_t* data, uint32_t len);

// Decodes up to maxFrames stereo frames (rounded down to whole blocks)
// into out, interleaved L R. With loop set, the end of the track jumps
// back to the loop start (the predictor state carries on, as the SPU's
// does) and the call always fills whole blocks; without it, it stops at
// the end. Returns the frames written.
uint32_t ygoAdpcmDecode(YgoAdpcm* s, int16_t* out, uint32_t maxFrames,
                        int loop);

#endif
