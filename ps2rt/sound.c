/*
 * sound.c -- the IOP sound side of Yu-Gi-Oh! CMC as native C: the
 * WinkySoundDriver RPC server (0x80006500, SNDCTLTX + the Sony modhsyn /
 * modsein / modmidi modules it hosts) and the libsd remote server
 * (0x80000701, SDRDRV), on the software SPU2 of spu2.c. The contract is
 * docs/ygo/sound.md (sections 2-7; "Implementation status" lists what is
 * modelled and what is not).
 *
 * Memory: the EE uploads everything itself. IOP addresses in the requests
 * point into rt.iop_ram (sceSifSetDma and the IOP heap of sif.c); BD and
 * voice-clip uploads copy IOP -> SPU2 RAM, so HD offsets and the clip's
 * SSA arithmetic work unchanged. HDs are read from IOP RAM at play time,
 * as modhsyn does.
 *
 * Time: the SPU2 is rendered up to the current EE cycle at every sound
 * RPC and at every vblank, and the vblank hands the field's frames to the
 * platform sink (sound_out.h). Deterministic.
 *
 * Or, with a sound thread (Ps2rtThreadOps.start_snd; the 3DS), not
 * exact by choice: each vblank sets how far to render and wakes the
 * thread, which mixes in blocks under a lock that the RPCs take to change
 * the SPU2's state. A request then takes effect at the next block's start
 * instead of at its EE cycle (within a field), and the mixing (~5 % of a
 * core in Area 1) leaves the EE's thread.
 *
 * WinkySoundDriver reply (64 bytes): word 0 the command's result, word 1
 * the IOP address of "WinkySoundDriver", word 2 the version 0x400, word 3
 * 0, bytes 16..63 the first 48 bytes of the request.
 */
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "ps2rt.h"
#include "spu2.h"
#include "sound_out.h"

#define NPORTS        33
#define STREAM_VOICE  20            /* L; R = 21 */
#define CLIP_VOICE    19            /* core 0 */
#define STREAM_PITCH  0x0eb3        /* 44100 Hz */
#define SE_LAST_VOICE 18            /* SE voices: 0..18 of both cores */
#define OUT_CAP       4096

static Spu2 *spu;
static uint64_t mixed;              /* frames rendered since boot */
static int16_t outbuf[OUT_CAP * 2];
static uint32_t outn;
static SndOutSink sink;
static void *sink_user;
static uint32_t chunk_max = 0x10000;    /* VoiceTrans chunk (init req[0]) */

static struct {
    uint32_t hd, bd;                /* IOP HD, SPU BD (0 = none) */
    int      type, vol;             /* bank type (0x10: 0, 0x16: 1), 0..127 */
} ports[NPORTS];

/* a BGM stream: the 4-entry block ring of SNDCTLTX, decoded in place */
typedef struct {
    uint32_t addr[2][4];            /* IOP addresses of the L / R blocks */
    uint32_t bsize[4];
    uint8_t  full[4], used[4];      /* used: bit ch = channel ch done */
    int      w;                     /* write index (0x0c / 0x0d) */
    int      rd[2];                 /* per-channel read index */
    uint32_t pos[2];                /* byte position in the block */
    int      live[2];               /* channel playing from blocks */
    int      paused, running;
} Stream;
static Stream streams[2];

void snd_out_set_sink(SndOutSink s, void *user)
{
    sink = s;
    sink_user = user;
}

/* ---- time ------------------------------------------------------------- */

static void flush_out(void)
{
    if (outn && sink)
        sink(outbuf, outn, sink_user);
    outn = 0;
}

/* the sound thread: target (frames) set by the vblank; lock held by the
 * mixer for a block and by an RPC for its changes */
static void *snd_ev;
static int snd_async;
static uint64_t snd_target;
static int snd_lock_word;
#define SND_BLOCK 256u

static void snd_lock(void)
{
    if (!snd_async)
        return;
    while (__atomic_exchange_n(&snd_lock_word, 1, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(&snd_lock_word, __ATOMIC_RELAXED))
            ;
}

static void snd_unlock(void)
{
    if (snd_async)
        __atomic_store_n(&snd_lock_word, 0, __ATOMIC_RELEASE);
}

static volatile int snd_at;          /* 0 waiting, 1 mixing, 2 handing out */

void rt_sound_diag(char *buf, size_t n, const void **ev)
{
    snprintf(buf, n, "sound: %s, lock %d, thread %s, mixed %llu of %llu",
             snd_async ? "thread" : "inline", snd_lock_word,
             snd_at == 0 ? "waiting" : snd_at == 1 ? "mixing" : "handing out",
             (unsigned long long)mixed, (unsigned long long)snd_target);
    *ev = snd_ev;
}

static void snd_thread(void *arg)
{
    (void)arg;
    for (;;) {
        snd_at = 0;
        rt.gs_thread->event_wait(snd_ev);
        uint64_t target = __atomic_load_n(&snd_target, __ATOMIC_ACQUIRE);
        while (mixed < target) {
            uint64_t n = target - mixed;
            if (n > SND_BLOCK)
                n = SND_BLOCK;
            if (n > OUT_CAP - outn)
                n = OUT_CAP - outn;
            snd_at = 1;
            snd_lock();
            /* no EE_PROF tag here: the tag is the main thread's */
            spu2_mix(spu, outbuf + 2 * outn, (uint32_t)n);
            snd_unlock();
            outn += (uint32_t)n;
            mixed += n;
            snd_at = 2;
            if (outn == OUT_CAP)
                flush_out();
        }
        snd_at = 2;
        flush_out();
    }
}

/* render the SPU2 up to the current virtual time */
static void advance(void)
{
    if (!spu || snd_async)
        return;
    uint64_t target = rt_cycles * (uint64_t)SPU2_RATE / RT_EE_HZ;
    while (mixed < target) {
        uint64_t n = target - mixed;
        if (n > OUT_CAP - outn)
            n = OUT_CAP - outn;
        uint64_t t0 = rt.clock ? rt.clock() : 0;
        EE_PROF_TAG_BEGIN(EE_TAG_SOUND);
        spu2_mix(spu, outbuf + 2 * outn, (uint32_t)n);
        EE_PROF_TAG_END();
        if (rt.clock)
            rt.prof_snd += rt.clock() - t0;
        outn += (uint32_t)n;
        mixed += n;
        if (outn == OUT_CAP)
            flush_out();
    }
}

void rt_sound_vblank(void)
{
    if (snd_async) {
        if (spu) {
            __atomic_store_n(&snd_target,
                             rt_cycles * (uint64_t)SPU2_RATE / RT_EE_HZ,
                             __ATOMIC_RELEASE);
            rt.gs_thread->event_signal(snd_ev);
        }
        return;
    }
    advance();
    flush_out();
}

void rt_sound_init(void)
{
    if (!spu)
        spu = (Spu2 *)malloc(sizeof *spu);
    if (!spu) {
        rt_log("sound: out of memory\n");
        return;
    }
    snd_lock();
    spu2_reset(spu);
    memset(ports, 0, sizeof ports);
    memset(streams, 0, sizeof streams);
    for (int i = 0; i < NPORTS; i++)
        ports[i].vol = 127;
    mixed = rt_cycles * (uint64_t)SPU2_RATE / RT_EE_HZ;
    outn = 0;
    snd_target = mixed;
    snd_unlock();
    if (!snd_ev && rt.gs_thread && rt.gs_thread->start_snd) {
        snd_ev = rt.gs_thread->event_new();
        if (snd_ev && rt.gs_thread->start_snd(snd_thread, NULL) == 0) {
            snd_async = 1;
            rt_log("sound: mixed on a thread of its own\n");
        }
    }
}

void rt_sound_close(void)
{
    if (snd_async)
        return;                     /* the thread hands out what it mixed */
    advance();
    flush_out();
}

/* ---- memory helpers ----------------------------------------------------- */

static int iop_ok(uint32_t a, uint32_t n)
{
    return a < RT_IOP_RAM_SIZE && n <= RT_IOP_RAM_SIZE - a;
}

static uint32_t iop32(uint32_t a)
{
    uint32_t v = 0;
    if (iop_ok(a, 4))
        memcpy(&v, rt.iop_ram + a, 4);
    return v;
}

static uint16_t iop16(uint32_t a)
{
    uint16_t v = 0;
    if (iop_ok(a, 2))
        memcpy(&v, rt.iop_ram + a, 2);
    return v;
}

static uint8_t iop8(uint32_t a)
{
    return iop_ok(a, 1) ? rt.iop_ram[a] : 0;
}

/* IOP -> SPU2 RAM (sceSdVoiceTrans) */
static void spu_upload(uint32_t src, uint32_t dst, uint32_t size)
{
    src &= RT_IOP_RAM_SIZE - 1;
    dst &= SPU2_RAM_SIZE - 1;
    if (size > RT_IOP_RAM_SIZE - src)
        size = RT_IOP_RAM_SIZE - src;
    if (size > SPU2_RAM_SIZE - dst)
        size = SPU2_RAM_SIZE - dst;
    memcpy(spu->ram + dst, rt.iop_ram + src, size);
}

/* ---- SE: Sony HD banks (modhsyn) ------------------------------------------ */

/* chunk table entry `i` of the HD chunk at `ck` (absolute), or 0 */
static uint32_t hd_entry(uint32_t ck, uint32_t i)
{
    if (i > iop32(ck + 12))
        return 0;
    uint32_t o = iop32(ck + 16 + 4 * i);
    return o == 0xffffffffu ? 0 : ck + o;
}

static int clamp127(int v)
{
    return v < 0 ? 0 : v > 127 ? 127 : v;
}

static Spu2Voice *se_alloc(int *pc, int *pi)
{
    Spu2Voice *best = NULL;
    for (int c = 0; c < 2; c++)
        for (int i = 0; i <= SE_LAST_VOICE; i++) {
            Spu2Voice *v = &spu->v[c][i];
            if (!spu2_voice_active(v)) {
                *pc = c; *pi = i;
                return v;
            }
            if (!best || v->age < best->age) {
                best = v; *pc = c; *pi = i;
            }
        }
    return best;
}

/* modsein note-on: every split of program `prog` whose key range holds
 * `note`, and in its sample set the samples whose velocity range holds
 * `vel`. Returns the voices started. */
static int se_note_on(int port, uint32_t hd, uint32_t bd, uint32_t id,
                      int prog, int note, int vel, int pan)
{
    if (!iop_ok(hd, 0x40) || memcmp(rt.iop_ram + hd, "IECSsreV", 8) ||
        memcmp(rt.iop_ram + hd + 0x10, "IECSdaeH", 8)) {
        rt_unimpl(0x5e000000u ^ hd, "sound: no HD at IOP %06x\n", hd);
        return 0;
    }
    uint32_t pck = iop32(hd + 0x24), sck = iop32(hd + 0x28),
             mck = iop32(hd + 0x2c), vck = iop32(hd + 0x30);
    if (pck == 0xffffffffu || sck == 0xffffffffu || mck == 0xffffffffu ||
        vck == 0xffffffffu)
        return 0;
    pck += hd; sck += hd; mck += hd; vck += hd;
    uint32_t p = hd_entry(pck, (uint32_t)prog);
    if (!p) {
        rt_unimpl(0x5e100000u ^ (uint32_t)prog, "sound: HD %06x has no "
                  "program %d\n", hd, prog);
        return 0;
    }
    int nsplit = iop8(p + 4), ssize = iop8(p + 5);
    int pvol = iop8(p + 6), ppan = (int8_t)iop8(p + 7);
    int ptr = (int8_t)iop8(p + 8), pdet = (int8_t)iop8(p + 9);
    int started = 0;
    for (int s = 0; s < nsplit; s++) {
        uint32_t sp = p + iop32(p) + (uint32_t)(s * ssize);
        if (note < iop8(sp + 2) || note > iop8(sp + 4))
            continue;
        int svol = iop8(sp + 16), span = (int8_t)iop8(sp + 17);
        int str = (int8_t)iop8(sp + 18), sdet = (int8_t)iop8(sp + 19);
        uint32_t ss = hd_entry(sck, iop16(sp));
        if (!ss)
            continue;
        int nsm = iop8(ss + 3);
        for (int k = 0; k < nsm; k++) {
            uint32_t sm = hd_entry(mck, iop16(ss + 4 + 2 * (uint32_t)k));
            if (!sm)
                continue;
            if (nsm > 1 && (vel < iop8(sm + 2) || vel > iop8(sm + 4)))
                continue;
            uint32_t vg = hd_entry(vck, iop16(sm));
            if (!vg)
                continue;
            uint32_t off = iop32(vg);
            int rate = iop16(vg + 4);
            int base = iop8(sm + 11), mdet = (int8_t)iop8(sm + 12);
            int mpan = (int8_t)iop8(sm + 13), mvol = iop8(sm + 16);
            double semis = note - base + ptr + str +
                           (pdet + sdet + mdet) / 128.0;
            double pf = 4096.0 * rate / SPU2_RATE * pow(2.0, semis / 12.0);
            int64_t vol = 0x3fffLL * vel * pvol * svol * mvol *
                          ports[port].vol / (127LL * 127 * 127 * 127 * 127);
            int pp = clamp127(pan + (ppan - 64) + (span - 64) + (mpan - 64));
            int64_t vl = vol * (127 - pp) / 63, vr = vol * pp / 64;
            int c = 0, i = 0;
            Spu2Voice *v = se_alloc(&c, &i);
            v->ssa = (bd + off) & (SPU2_RAM_SIZE - 1);
            v->pitch = (uint16_t)(pf > 0x3fff ? 0x3fff : pf);
            v->adsr1 = iop16(sm + 18);
            v->adsr2 = iop16(sm + 20);
            v->voll = (int16_t)(vl > vol ? vol : vl);
            v->volr = (int16_t)(vr > vol ? vol : vr);
            v->src = NULL;
            v->tag_id = id;
            v->tag_port = port;
            spu2_key_on(spu, c, i);
            started++;
        }
    }
    return started;
}

static void se_key_off(int port, uint32_t id, int all)
{
    for (int c = 0; c < 2; c++)
        for (int i = 0; i <= SE_LAST_VOICE; i++) {
            Spu2Voice *v = &spu->v[c][i];
            if (spu2_voice_active(v) && v->tag_port == port &&
                (all || v->tag_id == id))
                spu2_key_off(spu, c, i);
        }
}

/* ---- BGM streams ---------------------------------------------------------- */

static int stream_src(Spu2Voice *v, uint8_t frame[16])
{
    Stream *st = (Stream *)v->src_user;
    int ch = v == &spu->v[st - streams][STREAM_VOICE + 1];
    memset(frame, 0, 16);
    if (st->paused || !st->running)
        return 1;
    int r = st->rd[ch];
    if (!st->live[ch]) {
        if (!st->full[r])
            return 1;               /* nothing queued: silence */
        st->live[ch] = 1;
        st->pos[ch] = 0;
    }
    uint32_t a = st->addr[ch][r] + st->pos[ch];
    if (iop_ok(a, 16))
        memcpy(frame, rt.iop_ram + a, 16);
    frame[1] = 0;
    st->pos[ch] += 16;
    if (st->pos[ch] >= st->bsize[r]) {
        st->used[r] |= (uint8_t)(1u << ch);
        if (st->used[r] == 3) {     /* both channels done: slot free */
            st->full[r] = 0;
            st->used[r] = 0;
        }
        st->rd[ch] = (r + 1) & 3;
        st->pos[ch] = 0;
        st->live[ch] = 0;
    }
    return 1;
}

static void stream_reset(Stream *st)
{
    memset(st->full, 0, sizeof st->full);
    memset(st->used, 0, sizeof st->used);
    st->w = st->rd[0] = st->rd[1] = 0;
    st->live[0] = st->live[1] = 0;
    st->pos[0] = st->pos[1] = 0;
    st->paused = 0;
}

static void stream_start(int n)
{
    Stream *st = &streams[n];
    stream_reset(st);
    st->running = 1;
    for (int ch = 0; ch < 2; ch++) {
        Spu2Voice *v = &spu->v[n][STREAM_VOICE + ch];
        v->src = stream_src;
        v->src_user = st;
        v->pitch = STREAM_PITCH;
        v->adsr1 = 0;               /* as SNDCTLTX 0x1780: ADSR1 = ADSR2 = */
        v->adsr2 = 0;               /* 0, i.e. full level at once */
        spu2_key_on(spu, n, STREAM_VOICE + ch);
    }
}

static void stream_stop(int n)
{
    Stream *st = &streams[n];
    stream_reset(st);
    st->running = 0;
    for (int ch = 0; ch < 2; ch++) {
        Spu2Voice *v = &spu->v[n][STREAM_VOICE + ch];
        v->phase = ENV_OFF;
        v->env = 0;
    }
}

/* ---- WinkySoundDriver ------------------------------------------------------ */

static void put32(uint8_t *b, uint32_t rsize, uint32_t off, uint32_t v)
{
    if (off + 4 <= rsize)
        memcpy(b + off, &v, 4);
}

static uint32_t req32(const uint8_t *send, uint32_t ssize, uint32_t i)
{
    uint32_t v = 0;
    if (i * 4 + 4 <= ssize)
        memcpy(&v, send + i * 4, 4);
    return v;
}

#define REQ(i) req32(send, ssize, (i))

static int port_of(uint32_t w)
{
    return (int)((w & 0xff) % NPORTS);
}

static uint32_t winky(uint32_t cmd, const uint8_t *send, uint32_t ssize)
{
    switch (cmd) {
    case 0x01:                  /* init */
        chunk_max = REQ(0) ? REQ(0) : 0x10000;
        return 1;
    case 0x0a:                  /* stream engines init */
        stream_stop(0);
        stream_stop(1);
        return 1;
    case 0x02: case 0x10: case 0x16: {  /* bank load (MIDI / SE 0 / SE 1) */
        int port = port_of(REQ(8));
        ports[port].hd = REQ(4);
        ports[port].bd = REQ(5);
        ports[port].type = cmd == 0x16;
        return REQ(5);
    }
    case 0x03: case 0x11: case 0x17: {  /* one BD chunk */
        uint32_t left = REQ(1) - REQ(2);
        uint32_t n = left < chunk_max ? left : chunk_max;
        spu_upload(REQ(4), REQ(5), (n + 63) & ~63u);
        return REQ(5);
    }
    case 0x04:                  /* SQ load: no sequencer (sound.md) */
        rt_unimpl(0x5e040000u, "sound: SQ load (port %u): MIDI not "
                  "played\n", REQ(8) & 0xff);
        return 1;
    case 0x12: {                /* sequenced SE: bank + SQ + volume */
        int port = port_of(REQ(8));
        ports[port].hd = REQ(6);
        ports[port].bd = REQ(7);
        ports[port].vol = clamp127((int)REQ(1));
        rt_unimpl(0x5e120000u ^ (uint32_t)port, "sound: SQ jingle on port "
                  "%d: MIDI not played\n", port);
        return 1;
    }
    case 0x05: case 0x06: case 0x07: case 0x13: case 0x14:
        return 1;
    case 0x15:                  /* MIDI playing? never */
        return 0;
    case 0x08:                  /* MIDI BGM volume (port 0) */
        ports[0].vol = clamp127((int)REQ(1));
        return 1;
    case 0x09:                  /* all off on a port */
        se_key_off(port_of(REQ(0)), 0, 1);
        return 0;
    case 0x0b: {                /* stream (re)start */
        int n = REQ(8) & 1;
        stream_start(n);
        return 1;
    }
    case 0x0c: {                /* queue a block pair */
        Stream *st = &streams[REQ(8) & 1];
        if (st->full[st->w])
            return 0;
        st->addr[0][st->w] = REQ(4) & (RT_IOP_RAM_SIZE - 1);
        st->addr[1][st->w] = REQ(5) & (RT_IOP_RAM_SIZE - 1);
        st->bsize[st->w] = REQ(1) ? REQ(1) : 0x8000;
        st->full[st->w] = 1;
        st->used[st->w] = 0;
        st->w = (st->w + 1) & 3;
        return 1;
    }
    case 0x0d: {                /* may push? */
        Stream *st = &streams[REQ(8) & 1];
        return !st->full[st->w];
    }
    case 0x0e:                  /* one-buffer mode: unused by the game */
        rt_unimpl(0x5e0e0000u, "sound: stream one-buffer mode\n");
        return 1;
    case 0x0f:
        stream_stop(REQ(8) & 1);
        return 1;
    case 0x20:
        streams[REQ(8) & 1].paused ^= 1;
        return 1;
    case 0x18: {                /* SE play / stop */
        int port = port_of(REQ(8));
        uint32_t mode = REQ(0), id = REQ(2);
        if (mode == 2) {
            se_key_off(port, id, 0);
            return 1;
        }
        if (mode == 0) {
            ports[port].hd = REQ(6);
            ports[port].bd = REQ(7);
        }
        /* the modsein message {0xa0, prog, note, velocity} + the pan as
         * a separate word: mode 0 sends note req[5], velocity req[4],
         * pan req[3] (the boot jingle: 60, 127, 64); mode 1 note 0x3c,
         * velocity and pan 0 (read as full and centre) */
        int prog = (int)(REQ(1) & 0x7f);
        int note = mode == 0 ? (int)(REQ(5) & 0x7f) : 0x3c;
        int vel = mode == 0 ? (int)(REQ(4) & 0x7f) : 127;
        int pan = mode == 0 ? (int)(REQ(3) & 0x7f) : 64;
        if (!vel)
            vel = 127;
        if (RT_TRACING(RT_T_RPC))
            rt_trace(RT_T_RPC, "  SE port %d prog %d note %d vel %d pan "
                     "%d id %08x at frame %llu (vsync %u)\n", port, prog,
                     note, vel, pan, id, (unsigned long long)mixed,
                     rt.vsync_count);
        se_note_on(port, ports[port].hd, ports[port].bd, id, prog, note,
                   vel, pan);
        return 1;
    }
    case 0x19:
        rt_unimpl(0x5e190000u, "sound: SE parameter change ignored "
                  "(%08x %08x %08x %08x %08x %08x)\n", REQ(0), REQ(1),
                  REQ(2), REQ(3), REQ(4), REQ(5));
        return 0;
    case 0x1a: {                /* voice clip play */
        Spu2Voice *v = &spu->v[0][CLIP_VOICE];
        v->src = NULL;
        v->pitch = (uint16_t)REQ(1);
        v->voll = v->volr = (int16_t)REQ(5);
        v->adsr1 = 0;               /* not set by the driver: as for the */
        v->adsr2 = 0;               /* stream voices, full level */
        spu2_key_on(spu, 0, CLIP_VOICE);
        return 1;
    }
    case 0x1b: {                /* voice clip status */
        Spu2Voice *v = &spu->v[0][CLIP_VOICE];
        return spu2_voice_active(v) && v->voll &&
               !(spu->endx[0] & (1u << CLIP_VOICE));
    }
    case 0x1c:                  /* voice clip upload */
        spu_upload(REQ(4), REQ(5), REQ(1));
        spu->v[0][CLIP_VOICE].ssa = (REQ(5) - REQ(2)) & (SPU2_RAM_SIZE - 1);
        return 1;
    case 0x1d: {
        Spu2Voice *v = &spu->v[0][CLIP_VOICE];
        v->voll = v->volr = 0;
        spu2_key_off(spu, 0, CLIP_VOICE);
        return 1;
    }
    case 0x1e:                  /* hsyn output mode: not modelled */
        return 1;
    }
    rt_unimpl(0x50000000u ^ (cmd << 16), "WinkySoundDriver cmd %02x\n",
              cmd);
    return (uint32_t)-1;
}

/* ---- libsd remote ------------------------------------------------------ */

static int16_t *voice_param(uint32_t e)
{
    Spu2Voice *v = &spu->v[e & 1][((e >> 1) & 31) % SPU2_VOICES];
    switch ((e >> 8) & 0xff) {
    case 0: return &v->voll;
    case 1: return &v->volr;
    case 2: return (int16_t *)&v->pitch;
    case 3: return (int16_t *)&v->adsr1;
    case 4: return (int16_t *)&v->adsr2;
    }
    return NULL;
}

static uint32_t sdremote(uint32_t cmd, const uint8_t *send, uint32_t ssize)
{
    uint32_t e = REQ(1), val = REQ(2);
    uint32_t core = e & 1, voice = (e >> 1) & 31;
    switch (cmd & 0xfff0) {
    case 0x8010:                    /* SetParam */
        if (e & 0x80) {             /* core parameter */
            switch ((e >> 8) & 0xff) {
            case 0x09: spu->mvoll[core] = (int16_t)val; break;
            case 0x0a: spu->mvolr[core] = (int16_t)val; break;
            default: break;          /* EVOL, AVOL, BVOL: no reverb */
            }
        } else if (voice < SPU2_VOICES) {
            int16_t *p = voice_param(e);
            if (p)
                *p = (int16_t)val;
        }
        return 0;
    case 0x8020:                    /* GetParam */
        if (!(e & 0x80) && voice < SPU2_VOICES) {
            if (((e >> 8) & 0xff) == 5)
                return (uint32_t)spu->v[core][voice].env;
            int16_t *p = voice_param(e);
            return p ? (uint16_t)*p : 0;
        }
        return 0;
    case 0x8030:                    /* SetSwitch */
        switch ((e >> 8) & 0xff) {
        case 0x15:
            for (int i = 0; i < SPU2_VOICES; i++)
                if (val & (1u << i))
                    spu2_key_on(spu, (int)core, i);
            break;
        case 0x16:
            for (int i = 0; i < SPU2_VOICES; i++)
                if (val & (1u << i))
                    spu2_key_off(spu, (int)core, i);
            break;
        }
        return 0;
    case 0x8040:                    /* GetSwitch */
        return ((e >> 8) & 0xff) == 0x17 ? spu->endx[core] : 0;
    case 0x8050:                    /* SetAddr */
        if (voice < SPU2_VOICES) {
            Spu2Voice *v = &spu->v[core][voice];
            switch ((e >> 8) & 0xff) {
            case 0x20: v->ssa = val & (SPU2_RAM_SIZE - 1); break;
            case 0x21: v->lsa = val & (SPU2_RAM_SIZE - 1); break;
            }
        }
        return 0;
    }
    /* Init, Set/GetCoreAttr, effects, transfers (movie audio): accepted */
    return 0;
}

static int sound_rpc(uint32_t sid, uint32_t fno, uint8_t *send, uint32_t ssize,
                     uint8_t *recv, uint32_t rsize);

int rt_sound_rpc(uint32_t sid, uint32_t fno, uint8_t *send, uint32_t ssize,
                 uint8_t *recv, uint32_t rsize)
{
    if (!spu)
        rt_sound_init();
    advance();
    /* the mixer holds the lock for a block at a time, and the EE spun on it
     * for 2.7 % of its time: the calls the game makes every frame go
     * without. SetParam (volume, pitch: one aligned store each, which the
     * mixer reads only), the queries, "may push?" and the voice clip's
     * status (one load each) */
    uint32_t cmd = fno >> 16 & 0xffu;
    int free_ = sid == 0x80000701 ? (fno & 0xfff0u) == 0x8010u ||
                                    (fno & 0xfff0u) == 0x8020u ||
                                    (fno & 0xfff0u) == 0x8040u
                                  : cmd == 0x0d || cmd == 0x15 || cmd == 0x1b;
    if (!free_)
        snd_lock();
    int r = sound_rpc(sid, fno, send, ssize, recv, rsize);
    if (!free_)
        snd_unlock();
    return r;
}

static int sound_rpc(uint32_t sid, uint32_t fno, uint8_t *send, uint32_t ssize,
                     uint8_t *recv, uint32_t rsize)
{
    if (sid == 0x80000701) {
        uint32_t r = sdremote(fno, send, ssize);
        rt_trace(RT_T_RPC, "  sdremote %x %08x %08x -> %x\n", fno,
                 req32(send, ssize, 1), req32(send, ssize, 2), r);
        put32(recv, rsize, 0, r);
        return 0;
    }
    uint32_t cmd = (fno >> 16) & 0xff, result;
    if ((fno & 0xffffu) || cmd > 0x20) {
        rt_unimpl(0x50000000u ^ fno, "WinkySoundDriver fno %08x\n", fno);
        result = (uint32_t)-1;
    } else {
        result = winky(cmd, send, ssize);
    }
    if (RT_TRACING(RT_T_RPC) && cmd != 0x0d)
        rt_trace(RT_T_RPC, "  winky %02x [%x %x %x %x %x %x %x %x %x] -> "
                 "%x\n", cmd, req32(send, ssize, 0), req32(send, ssize, 1),
                 req32(send, ssize, 2), req32(send, ssize, 3),
                 req32(send, ssize, 4), req32(send, ssize, 5),
                 req32(send, ssize, 6), req32(send, ssize, 7),
                 req32(send, ssize, 8), result);
    if (cmd == 0x1f)
        return 0;                   /* the driver leaves word 0 alone */
    put32(recv, rsize, 0, result);
    put32(recv, rsize, 4, 0x00012960u);
    put32(recv, rsize, 8, 0x400);
    put32(recv, rsize, 12, 0);
    if (rsize > 16) {
        uint32_t n = rsize - 16 < 48 ? rsize - 16 : 48;
        if (n > ssize)
            n = ssize;
        memcpy(recv + 16, send, n);
    }
    return 0;
}
