// Yu-Gi-Oh! CMC: the D_*.BIN containers' tables of contents and packs.
//
// A C port of tools/ygo_disc.py (see docs/ygo/formats.md). The containers
// have no header; their offset tables live in the ELF (SLUS_209.40):
//
//   0x00414fb0  char *name[32]     slot -> "D_MAP.BIN", ... ("" = unused)
//   0x00415030  u32  *offsets[32]  slot -> offset table, or -1
//
// An offset table is u32 byte offsets closed by a sentinel equal to the
// container's file size; entry i is [off[i], off[i+1]).
//
// Plain C and stdio only, so the host check (tools/ygo_c_check.py) builds
// it with gcc too.
#ifndef YGO_DISC_H
#define YGO_DISC_H

#include <stddef.h>
#include <stdint.h>

#define YGO_SLOTS 32

typedef struct {
    char     root[256];          // directory holding the disc files, ends in '/'
    uint8_t* elf;                // the whole ELF
    size_t   elfSize;
    char     names[YGO_SLOTS][32];
    uint32_t tables[YGO_SLOTS];  // offset table vaddr, or 0xffffffff
} YgoDisc;

// Reads the ELF at <root>SLUS_209.40 and its name/offset-table pointers.
// root must end in '/'. Returns 0 on success.
int  ygoDiscOpen(YgoDisc* d, const char* root);
void ygoDiscClose(YgoDisc* d);

// The container's offset table (count entries + the sentinel, so
// count + 1 words), malloc'd; NULL if it has none or it is broken.
uint32_t* ygoDiscOffsets(const YgoDisc* d, const char* name, int* count);

// One entry's bytes, malloc'd (size in *size; an empty entry gives a
// 1-byte allocation and *size 0). NULL on error.
uint8_t* ygoDiscRead(const YgoDisc* d, const char* name, int index,
                     uint32_t* size);

// A "pack" entry's sub-files (self-relative u32 offsets, see
// ygo_disc.unpack). Fills up to max {offset, size} pairs and returns the
// sub-file count, or 0 when the bytes are not a pack.
typedef struct {
    uint32_t offset;
    uint32_t size;
} YgoSub;

int ygoUnpack(const uint8_t* b, uint32_t len, YgoSub* out, int max);

#endif
