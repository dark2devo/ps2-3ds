/* gs_dump.h -- the GS stream dump format (writer and reader helpers).
 *
 * A dump records everything the GS receives, so a frame can be replayed
 * without the game (gs/tools/gsdump_render). All fields little endian.
 *
 *   file header, 16 bytes:
 *     char magic[8] = "PS2GSDMP"
 *     u32  version  = 1
 *     u32  flags    = 0
 *
 *   then records, each an 8-byte header and a payload:
 *     u8   type     GSDUMP_*
 *     u8   path     GIF path 1/2/3 for GSDUMP_GIF, else 0
 *     u16  pad      0
 *     u32  len      payload bytes
 *     u8   payload[len]
 *
 *   type 0 GSDUMP_PRIV   len 16: u32 reg (offset from 0x12000000, or the
 *                        full address), u32 pad, u64 value
 *   type 1 GSDUMP_GIF    len 16*n: n GIF qwords as sent on that path (a
 *                        packet may span records)
 *   type 2 GSDUMP_VSYNC  len 0 (or 4: u32 field): a field ends -- the
 *                        replayer reads the display here, then gs_vsync()
 *   type 3 GSDUMP_VRAM   len 4194304: a full local-memory snapshot (lets a
 *                        dump start mid-game)
 *   type 4 GSDUMP_REG    len 16: u32 general-register address (A+D), u32
 *                        pad, u64 value -- a direct write outside GIF
 *
 * Unknown types are skipped by len. Writers: open with gsdump_open(),
 * append with the gsdump_* calls, close with fclose().
 */
#ifndef GS_DUMP_H
#define GS_DUMP_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GSDUMP_MAGIC "PS2GSDMP"
#define GSDUMP_VERSION 1u

enum {
    GSDUMP_PRIV = 0,
    GSDUMP_GIF = 1,
    GSDUMP_VSYNC = 2,
    GSDUMP_VRAM = 3,
    GSDUMP_REG = 4
};

typedef struct gsdump_rec {
    uint8_t type, path;
    uint16_t pad;
    uint32_t len;
} gsdump_rec;

static inline void gsdump_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static inline uint32_t gsdump_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static inline uint64_t gsdump_get64(const uint8_t *p)
{
    return (uint64_t)gsdump_get32(p) | (uint64_t)gsdump_get32(p + 4) << 32;
}

static inline FILE *gsdump_open(const char *path)
{
    uint8_t h[16];
    FILE *f = fopen(path, "wb");
    if (!f) return NULL;
    memcpy(h, GSDUMP_MAGIC, 8);
    gsdump_put32(h + 8, GSDUMP_VERSION);
    gsdump_put32(h + 12, 0);
    fwrite(h, 1, 16, f);
    return f;
}

static inline void gsdump_record(FILE *f, int type, int path, const void *data, uint32_t len)
{
    uint8_t h[8];
    h[0] = (uint8_t)type; h[1] = (uint8_t)path; h[2] = h[3] = 0;
    gsdump_put32(h + 4, len);
    fwrite(h, 1, 8, f);
    if (len) fwrite(data, 1, len, f);
}

static inline void gsdump_reg16(FILE *f, int type, uint32_t reg, uint64_t v)
{
    uint8_t p[16];
    gsdump_put32(p, reg);
    gsdump_put32(p + 4, 0);
    gsdump_put32(p + 8, (uint32_t)v);
    gsdump_put32(p + 12, (uint32_t)(v >> 32));
    gsdump_record(f, type, 0, p, 16);
}

static inline void gsdump_priv(FILE *f, uint32_t reg, uint64_t v)
{
    gsdump_reg16(f, GSDUMP_PRIV, reg, v);
}

/* qwords: n * 16 bytes, little endian (a gs_u128 array on a LE host) */
static inline void gsdump_gif(FILE *f, int path, const void *qwords, uint32_t n)
{
    gsdump_record(f, GSDUMP_GIF, path, qwords, n * 16u);
}

static inline void gsdump_vsync(FILE *f, uint32_t field)
{
    uint8_t p[4];
    gsdump_put32(p, field);
    gsdump_record(f, GSDUMP_VSYNC, 0, p, 4);
}

/* Reader. gsdump_check_header() first (0 = ok); then gsdump_read()
 * returns 1 with a record (payload in *buf, grown with realloc), 0 at the
 * end, -1 on a short or bad file. */
static inline int gsdump_check_header(FILE *f)
{
    uint8_t h[16];
    if (fread(h, 1, 16, f) != 16 || memcmp(h, GSDUMP_MAGIC, 8)) return -1;
    return gsdump_get32(h + 8) == GSDUMP_VERSION ? 0 : -1;
}

static inline int gsdump_read(FILE *f, gsdump_rec *r, uint8_t **buf, size_t *cap)
{
    uint8_t h[8];
    size_t got = fread(h, 1, 8, f);
    if (got == 0) return 0;
    if (got != 8) return -1;
    r->type = h[0]; r->path = h[1]; r->pad = 0;
    r->len = gsdump_get32(h + 4);
    if (r->len > *cap) {
        uint8_t *nb = (uint8_t *)realloc(*buf, r->len);
        if (!nb) return -1;
        *buf = nb;
        *cap = r->len;
    }
    if (r->len && fread(*buf, 1, r->len, f) != r->len) return -1;
    return 1;
}

#endif
