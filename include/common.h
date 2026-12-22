#ifndef COMMON_H
#define COMMON_H

#include "include_asm.h"
#include "types.h"

#define NULL 0

#if defined(PORT_PS3)
/* gCommonRes is a 32-bit PS2 data symbol. Never store native PPU pointers in that slot. */
#define gCommonRes Port_CommonRes
#define gProgress Port_Progress

/* Battle data files (common, character, stage, HUD, script) are PS2 little-endian. Header words and scalar
   fields of those files are read through these helpers; the PS3 is big-endian, everywhere else a native read
   is correct. */
static inline u16 Port_ReadLe16(const void *p) {
    const u8 *b = (const u8 *)p;
    return (u16)(b[0] | b[1] << 8);
}

static inline u32 Port_ReadLe32(const void *p) {
    const u8 *b = (const u8 *)p;
    return (u32)b[0] | (u32)b[1] << 8 | (u32)b[2] << 16 | (u32)b[3] << 24;
}
#else
#define Port_ReadLe16(p) (*(const u16 *)(p))
#define Port_ReadLe32(p) (*(const u32 *)(p))
#endif

#define Port_ReadLeS32(p) ((s32)Port_ReadLe32(p))

/* GS registers with named fields inside a packet. The GS side reads each one as a single 64-bit number, so the
   big-endian PS3 needs the fields in the opposite order. GS_R..GS_A index a colour kept as an array, GS_WORD(n)
   the words of a packet written as u32. */
#if defined(PORT_PS3)
#define GS_RGBAQ_FIELDS f32 q; u8 a, b, g, r
#define GS_RGBAQ_ARRAY f32 q; u8 rgba[4]
#define GS_ST_FIELDS f32 t, s
#define GS_UV_FIELDS u32 pad; u16 v, u
#define GS_R 3
#define GS_G 2
#define GS_B 1
#define GS_A 0
#define GS_WORD(n) ((n) ^ 1)
#else
#define GS_RGBAQ_FIELDS u8 r, g, b, a; f32 q
#define GS_RGBAQ_ARRAY u8 rgba[4]; f32 q
#define GS_ST_FIELDS f32 s, t
#define GS_UV_FIELDS u16 u, v; u32 pad
#define GS_R 0
#define GS_G 1
#define GS_B 2
#define GS_A 3
#define GS_WORD(n) (n)
#endif

#endif
