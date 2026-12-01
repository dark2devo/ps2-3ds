// Yu-Gi-Oh! CMC: "Q_" (8-bit) and "q_" (4-bit) sprite sheets to RGBA.
//
// A C port of tools/ygo_tex.py's parse()/decode(); the output is the same
// bytes, pixel for pixel (checked by tools/ygo_c_check.py). Plain C.
//
//   +0x00  "Q_" or "q_", u16 n images
//   +0x04  n x { u32 pixel offset, u32 placement (low byte = palette),
//                u16 w, u16 h, u16 anchor x, u16 anchor y }
//   then   u32 colour count, u16 PSMCT16 palette (R bits 0-4, G 5-9, B 10-14)
//   then   pixels, linear rows; q_ low nibble = left pixel
//
// Colour 0 of each palette is the key (green 0x03e0); with key set it
// comes out with alpha 0 (its RGB kept, as ygo_tex.py --key does).
#ifndef YGO_TEX_H
#define YGO_TEX_H

#include <stdint.h>

typedef struct {
    uint32_t offset;
    uint32_t place;
    uint16_t w, h;
    uint16_t a, b;   // anchor
} YgoTexImage;

// Number of images in the sheet, or -1 if it is not a valid Q_/q_ sheet.
int ygoTexCount(const uint8_t* b, uint32_t len);

// Image i's record. Returns 0 on success.
int ygoTexImage(const uint8_t* b, uint32_t len, int i, YgoTexImage* out);

// Image i to RGBA (w * h * 4 bytes in out). Returns 0 on success.
int ygoTexDecode(const uint8_t* b, uint32_t len, int i, int key,
                 uint8_t* out);

#endif
