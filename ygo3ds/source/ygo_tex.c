// Yu-Gi-Oh! CMC: Q_/q_ sprite sheets to RGBA. A port of tools/ygo_tex.py;
// see ygo_tex.h.

#include "ygo_tex.h"

static uint32_t rd32(const uint8_t* p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint16_t rd16(const uint8_t* p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

int ygoTexCount(const uint8_t* b, uint32_t len)
{
    uint32_t n, p, ncol;

    if (len < 4 || b[1] != '_' || (b[0] != 'Q' && b[0] != 'q')) return -1;
    n = rd16(b + 2);
    p = 4 + 16 * n;
    if ((uint64_t)p + 4 > len) return -1;
    ncol = rd32(b + p);
    if ((uint64_t)p + 4 + 2 * (uint64_t)ncol > len) return -1;
    return (int)n;
}

int ygoTexImage(const uint8_t* b, uint32_t len, int i, YgoTexImage* out)
{
    const uint8_t* r;
    int            n = ygoTexCount(b, len);

    if (n < 0 || i < 0 || i >= n) return -1;
    r = b + 4 + 16 * i;
    out->offset = rd32(r);
    out->place = rd32(r + 4);
    out->w = rd16(r + 8);
    out->h = rd16(r + 10);
    out->a = rd16(r + 12);
    out->b = rd16(r + 14);
    return 0;
}

// ygo_tex.rgba(): 5-bit channels scaled with c * 255 // 31.
static void rgba(uint16_t c, int clear, uint8_t* o)
{
    o[0] = (uint8_t)((c & 31) * 255 / 31);
    o[1] = (uint8_t)(((c >> 5) & 31) * 255 / 31);
    o[2] = (uint8_t)(((c >> 10) & 31) * 255 / 31);
    o[3] = clear ? 0 : 255;
}

int ygoTexDecode(const uint8_t* b, uint32_t len, int i, int key,
                 uint8_t* out)
{
    YgoTexImage r;
    uint8_t     lut[256][4];
    uint32_t    ncol, palAt, base, per, need, k, npx;
    int         four, n;

    n = ygoTexCount(b, len);
    if (ygoTexImage(b, len, i, &r)) return -1;
    four = b[0] == 'q';
    per = four ? 16 : 256;
    palAt = 4 + 16 * (uint32_t)n;
    ncol = rd32(b + palAt);
    base = (r.place & 0xff) * per;
    // The image's palette; colours past the table come out magenta, as
    // ygo_tex.py pads them.
    for (k = 0; k < per; k++) {
        uint32_t c = base + k;

        if (c < ncol)
            rgba(rd16(b + palAt + 4 + 2 * c), key && c % per == 0, lut[k]);
        else {
            lut[k][0] = 0xff;
            lut[k][1] = 0;
            lut[k][2] = 0xff;
            lut[k][3] = 0xff;
        }
    }
    npx = (uint32_t)r.w * r.h;
    need = four ? (npx + 1) / 2 : npx;
    if ((uint64_t)r.offset + need > len) return -1;
    for (k = 0; k < npx; k++) {
        unsigned idx;

        if (four) {
            uint8_t v = b[r.offset + k / 2];
            idx = k & 1 ? v >> 4 : v & 15;
        } else
            idx = b[r.offset + k];
        out[4 * k + 0] = lut[idx][0];
        out[4 * k + 1] = lut[idx][1];
        out[4 * k + 2] = lut[idx][2];
        out[4 * k + 3] = lut[idx][3];
    }
    return 0;
}
