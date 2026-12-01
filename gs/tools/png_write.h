/* png_write.h -- a minimal RGBA8 PNG writer (zlib stored blocks, no
 * compression; dependency-free). */
#ifndef GS_PNG_WRITE_H
#define GS_PNG_WRITE_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t png_crc_table[256];

static void png_crc_init(void)
{
    uint32_t c, n, k;
    for (n = 0; n < 256; n++) {
        c = n;
        for (k = 0; k < 8; k++) c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1;
        png_crc_table[n] = c;
    }
}

static uint32_t png_crc(uint32_t c, const uint8_t *p, size_t n)
{
    while (n--) c = png_crc_table[(c ^ *p++) & 255] ^ (c >> 8);
    return c;
}

static void png_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static void png_chunk(FILE *f, const char *type, const uint8_t *d, size_t n)
{
    uint8_t h[8], t[4];
    uint32_t c;
    png_be32(h, (uint32_t)n);
    memcpy(h + 4, type, 4);
    fwrite(h, 1, 8, f);
    if (n) fwrite(d, 1, n, f);
    c = png_crc(0xffffffffu, h + 4, 4);
    c = png_crc(c, d, n) ^ 0xffffffffu;
    png_be32(t, c);
    fwrite(t, 1, 4, f);
}

/* returns 0 on success */
static int png_write_rgba(const char *path, const uint8_t *rgba, int w, int h)
{
    size_t row = (size_t)w * 4 + 1, raw_n = row * (size_t)h, nblk = (raw_n + 65534) / 65535;
    size_t z_n = 2 + raw_n + nblk * 5 + 4, i, o = 0, p = 0;
    uint8_t *raw = (uint8_t *)malloc(raw_n), *z = (uint8_t *)malloc(z_n), ihdr[13];
    uint32_t a = 1, b = 0;
    FILE *f;
    int y;
    if (!raw || !z) { free(raw); free(z); return -1; }
    png_crc_init();
    for (y = 0; y < h; y++) {
        raw[y * row] = 0;
        memcpy(raw + y * row + 1, rgba + (size_t)y * w * 4, (size_t)w * 4);
    }
    z[o++] = 0x78; z[o++] = 0x01;
    while (p < raw_n) {
        size_t n = raw_n - p > 65535 ? 65535 : raw_n - p;
        z[o++] = (uint8_t)(p + n == raw_n);
        z[o++] = (uint8_t)n; z[o++] = (uint8_t)(n >> 8);
        z[o++] = (uint8_t)~n; z[o++] = (uint8_t)(~n >> 8);
        memcpy(z + o, raw + p, n);
        o += n; p += n;
    }
    for (i = 0; i < raw_n; i++) { a = (a + raw[i]) % 65521; b = (b + a) % 65521; }
    png_be32(z + o, b << 16 | a); o += 4;
    f = fopen(path, "wb");
    if (!f) { free(raw); free(z); return -1; }
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    png_be32(ihdr, (uint32_t)w); png_be32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8; ihdr[9] = 6; ihdr[10] = ihdr[11] = ihdr[12] = 0;
    png_chunk(f, "IHDR", ihdr, 13);
    png_chunk(f, "IDAT", z, o);
    png_chunk(f, "IEND", NULL, 0);
    fclose(f);
    free(raw); free(z);
    return 0;
}

#endif
