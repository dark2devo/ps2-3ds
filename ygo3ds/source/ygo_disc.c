// Yu-Gi-Oh! CMC: the D_*.BIN tables of contents and packs. A port of
// tools/ygo_disc.py; see ygo_disc.h.

#include "ygo_disc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NAME_TABLE   0x00414fb0u
#define OFFSET_TABLE 0x00415030u
#define MAX_ENTRIES  100000

static uint32_t rd32(const uint8_t* p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint16_t rd16(const uint8_t* p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

// vaddr -> file offset through the file-backed PT_LOAD segments, as
// ygo_disc.Elf.off. Returns -1 when the address is outside them (or the
// 4 bytes from it run past the file).
static long elfOff(const YgoDisc* d, uint32_t va)
{
    uint32_t phoff = rd32(d->elf + 0x1c);
    unsigned phnum = rd16(d->elf + 0x2c);
    unsigned i;

    for (i = 0; i < phnum; i++) {
        const uint8_t* ph = d->elf + phoff + 32 * i;
        uint32_t       off, sva, fsz;

        if (phoff + 32 * (i + 1) > d->elfSize) break;
        off = rd32(ph + 4);
        sva = rd32(ph + 8);
        fsz = rd32(ph + 16);
        if (fsz && sva <= va && va - sva < fsz) {
            uint32_t o = off + (va - sva);
            return o + 4 <= d->elfSize ? (long)o : -1;
        }
    }
    return -1;
}

static int elfU32(const YgoDisc* d, uint32_t va, uint32_t* out)
{
    long o = elfOff(d, va);

    if (o < 0) return -1;
    *out = rd32(d->elf + o);
    return 0;
}

static long fileSize(const char* path)
{
    FILE* f = fopen(path, "rb");
    long  n;

    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -1;
    }
    n = ftell(f);
    fclose(f);
    return n;
}

int ygoDiscOpen(YgoDisc* d, const char* root)
{
    char  path[320];
    FILE* f;
    long  n;
    int   i;

    memset(d, 0, sizeof *d);
    snprintf(d->root, sizeof d->root, "%s", root);
    snprintf(path, sizeof path, "%sSLUS_209.40", root);
    n = fileSize(path);
    if (n < 0x40) return -1;
    f = fopen(path, "rb");
    if (!f) return -1;
    d->elf = malloc((size_t)n);
    if (!d->elf || fread(d->elf, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        ygoDiscClose(d);
        return -1;
    }
    fclose(f);
    d->elfSize = (size_t)n;
    if (memcmp(d->elf, "\x7f" "ELF", 4) != 0) {
        ygoDiscClose(d);
        return -1;
    }
    for (i = 0; i < YGO_SLOTS; i++) {
        uint32_t nameVa, tbl;
        long     o;
        size_t   k;

        if (elfU32(d, NAME_TABLE + 4 * i, &nameVa) ||
            elfU32(d, OFFSET_TABLE + 4 * i, &tbl)) {
            ygoDiscClose(d);
            return -1;
        }
        o = elfOff(d, nameVa);
        if (o < 0) {
            ygoDiscClose(d);
            return -1;
        }
        for (k = 0; k + 1 < sizeof d->names[i] && (size_t)o + k < d->elfSize &&
                    d->elf[o + k];
             k++)
            d->names[i][k] = (char)d->elf[o + k];
        d->names[i][k] = 0;
        d->tables[i] = tbl;
    }
    return 0;
}

void ygoDiscClose(YgoDisc* d)
{
    free(d->elf);
    d->elf = NULL;
    d->elfSize = 0;
}

uint32_t* ygoDiscOffsets(const YgoDisc* d, const char* name, int* count)
{
    char path[320];
    long size;
    int  i;

    snprintf(path, sizeof path, "%s%s", d->root, name);
    size = fileSize(path);
    if (size < 0) return NULL;
    for (i = 0; i < YGO_SLOTS; i++) {
        uint32_t* offs = NULL;
        int       n = 0, cap = 0;

        if (strcmp(d->names[i], name) != 0 || d->tables[i] == 0xffffffffu)
            continue;
        for (;;) {
            uint32_t v;

            if (elfU32(d, d->tables[i] + 4 * n, &v)) break;
            v &= 0x7fffffffu;
            if (n == cap) {
                uint32_t* g;

                cap = cap ? cap * 2 : 256;
                g = realloc(offs, cap * sizeof *offs);
                if (!g) break;
                offs = g;
            }
            offs[n++] = v;
            if (v == (uint32_t)size) {
                *count = n - 1;
                return offs;
            }
            if (v > (uint32_t)size || n > MAX_ENTRIES) break;
        }
        free(offs);
        return NULL;
    }
    return NULL;
}

uint8_t* ygoDiscRead(const YgoDisc* d, const char* name, int index,
                     uint32_t* size)
{
    char      path[320];
    uint32_t* offs;
    uint32_t  n;
    uint8_t*  buf;
    FILE*     f;
    int       count;

    offs = ygoDiscOffsets(d, name, &count);
    if (!offs) return NULL;
    if (index < 0 || index >= count || offs[index + 1] < offs[index]) {
        free(offs);
        return NULL;
    }
    n = offs[index + 1] - offs[index];
    snprintf(path, sizeof path, "%s%s", d->root, name);
    f = fopen(path, "rb");
    buf = malloc(n ? n : 1);
    if (!f || !buf || fseek(f, (long)offs[index], SEEK_SET) != 0 ||
        fread(buf, 1, n, f) != n) {
        if (f) fclose(f);
        free(buf);
        free(offs);
        return NULL;
    }
    fclose(f);
    free(offs);
    *size = n;
    return buf;
}

int ygoUnpack(const uint8_t* b, uint32_t len, YgoSub* out, int max)
{
    uint32_t hdr, prev, k;
    int      n = 0;

    if (len < 8) return 0;
    hdr = rd32(b);
    if (hdr < 8 || hdr > 0x400 || hdr % 4 || hdr >= len) return 0;
    prev = hdr;
    for (k = 1; k < hdr / 4; k++) {
        uint32_t w = rd32(b + 4 * k);
        uint64_t a;

        if (w == 0) break;
        a = (uint64_t)w + 4 * k;
        if (a < prev || a > len) return 0;
        if (n < max) {
            out[n].offset = prev;
            out[n].size = (uint32_t)a - prev;
        }
        n++;
        prev = (uint32_t)a;
    }
    return n;
}
