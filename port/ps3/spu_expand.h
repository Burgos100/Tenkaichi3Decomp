/* Shared description of one palette-expansion job, used by the PPU driver and the SPU program.
 * The pool the SPU writes into is RSX-visible main memory, so the RSX samples the result exactly
 * like the old PPU expansion: same A8R8G8B8 words, same hardware bilinear filtering. */
#ifndef BT3_SPU_EXPAND_H
#define BT3_SPU_EXPAND_H

#include <stdint.h>

#define SPU_EXPAND_NSPE 6
#define SPU_EXPAND_JOB_SIZE 64

/* The job's source is the composed cross-format map: map[x] = source byte << 1 | nibble. */
#define SPU_EXPAND_MAP 1u
/* The source bytes hold two 4-bit indices, low nibble first. */
#define SPU_EXPAND_SRC4 2u
/* The decoded index buffer is 4-bit (mask the byte to 15). */
#define SPU_EXPAND_MASK16 4u

typedef struct {
    uint32_t dst;    /* A8R8G8B8 destination in the RSX texture pool */
    uint32_t src;    /* linear upload source (picture bytes, indices, or decoded idx) */
    uint32_t map;    /* composed map, or 0 */
    uint32_t pal;    /* 256 GS palette words */
    uint32_t w, h;
    uint32_t src_w, src_h; /* source extent (map: picture size; otherwise row bytes x rows) */
    uint32_t pitch;        /* destination pitch in bytes */
    uint32_t flags;
    uint32_t pad[6]; /* keeps the job 64 bytes so one aligned DMA reads it */
} SpuExpandJob;

#endif
