/*
 * spu2.h -- a software SPU2: 2 MB of sound RAM and 48 PS-ADPCM voices
 * (2 cores x 24) mixed to 48 kHz stereo s16. Portable C, no host clock:
 * the caller renders exactly the frames that virtual time asks for.
 *
 * The voice model is the SPU2's: start / loop / next addresses in sound
 * RAM, 4.12 pitch (0x1000 = 48 kHz), the ADPCM block flags (bit 2 sets
 * the loop address, bit 0 ends the block: bit 1 set = jump to the loop
 * address, clear = the voice stops and ENDX is set), the ADSR envelope
 * with the SPU2 rate rules, fixed VOLL/VOLR (sweep modes are read as
 * their target 0x3fff), per-core master volume. Not modelled: reverb
 * (EVOL/VMIXE*), noise, pitch modulation, IRQ addresses, the dry VMIX
 * masks (every voice is dry).
 *
 * A voice may take its ADPCM frames from a callback instead of sound RAM
 * (the BGM streams of sound.c decode straight from IOP RAM blocks); the
 * block flags are then ignored.
 */
#ifndef PS2RT_SPU2_H
#define PS2RT_SPU2_H

#include <stdint.h>

#define SPU2_RAM_SIZE  0x200000u
#define SPU2_VOICES    24               /* per core */
#define SPU2_RATE      48000

struct Spu2Voice;
/* fill frame[16] with the voice's next ADPCM block; return 0 to stop it */
typedef int (*Spu2Source)(struct Spu2Voice *v, uint8_t frame[16]);

enum { ENV_OFF = 0, ENV_ATTACK, ENV_DECAY, ENV_SUSTAIN, ENV_RELEASE };

typedef struct Spu2Voice {
    /* registers */
    uint32_t ssa, lsa, nax;             /* byte addresses in sound RAM */
    uint16_t pitch, adsr1, adsr2;
    int16_t  voll, volr;
    /* state */
    uint32_t counter;                   /* 12-bit sample phase */
    int16_t  dec[28];
    int      dpos;                      /* next sample of dec[] */
    int32_t  s1, s2;                    /* ADPCM history */
    int16_t  cur, old;                  /* interpolation pair */
    uint8_t  flags;                     /* flags of the decoded block */
    int      phase;                     /* ENV_* */
    int32_t  env;                       /* 0..0x7fff */
    uint32_t env_cnt;
    /* optional frame source (streams) */
    Spu2Source src;
    void    *src_user;
    /* owner tag for the sound driver (SE instance id, port) */
    uint32_t tag_id;
    int      tag_port;
    uint32_t age;                       /* key-on order, for stealing */
} Spu2Voice;

typedef struct Spu2 {
    uint8_t   ram[SPU2_RAM_SIZE];
    Spu2Voice v[2][SPU2_VOICES];
    uint32_t  endx[2];
    int16_t   mvoll[2], mvolr[2];
    uint32_t  age;
} Spu2;

void spu2_reset(Spu2 *s);
void spu2_key_on(Spu2 *s, int core, int voice);
void spu2_key_off(Spu2 *s, int core, int voice);
/* a voice is audible: keyed on and not at the end of its release */
int  spu2_voice_active(const Spu2Voice *v);
/* render frames of stereo s16 (interleaved L,R) */
void spu2_mix(Spu2 *s, int16_t *out, uint32_t frames);

/* PS-ADPCM block -> 28 samples */
void spu2_decode_block(const uint8_t *blk, int16_t out[28], int32_t *s1,
                       int32_t *s2);

#endif
