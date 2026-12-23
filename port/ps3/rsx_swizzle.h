/* The order of texels that the RSX reads fastest, for sides that are powers of two: the bits of x and y in turns, x's first,
   and what the longer side has left over them. port/tests/ps3swizzle checks it. */
#ifndef BT3_RSX_SWIZZLE_H
#define BT3_RSX_SWIZZLE_H
#include <stdint.h>

static uint32_t swizzle_even_bits(uint32_t v) { /* bits 0, 2, 4... side by side */
    v &= 0x55555555u;
    v = (v | v >> 1) & 0x33333333u;
    v = (v | v >> 2) & 0x0F0F0F0Fu;
    v = (v | v >> 4) & 0x00FF00FFu;
    return (v | v >> 8) & 0xFFFFu;
}

/* `to` is written from its start to its end, as video memory likes; `from` has `pitch` texels from one row to the next. */
static void swizzle(uint32_t *to, const uint32_t *from, uint32_t w, uint32_t h, uint32_t pitch) {
    typedef uint64_t Pair __attribute__((may_alias));
    uint32_t block = w >= 4 && h >= 4 ? 4 : 1, bw = w / block, bh = h / block, side = bw < bh ? bw : bh, i;

    for (i = 0; i < bw * bh; i++) {
        uint32_t in = i & (side * side - 1), over = i / (side * side) * side;
        uint32_t x = swizzle_even_bits(in) + (bw > bh ? over : 0), y = swizzle_even_bits(in >> 1) + (bw > bh ? 0 : over);
        const uint32_t *row = from + y * block * pitch + x * block;

        if (block == 1) {
            to[i] = *row;
        } else { /* two rows of two pairs, twice */
            const Pair *a = (const Pair *)row, *b = (const Pair *)(row + pitch), *c = (const Pair *)(row + 2 * pitch), *d = (const Pair *)(row + 3 * pitch);
            Pair *o = (Pair *)(to + i * 16);
            o[0] = a[0]; o[1] = b[0]; o[2] = a[1]; o[3] = b[1];
            o[4] = c[0]; o[5] = d[0]; o[6] = c[1]; o[7] = d[1];
        }
    }
}
#endif
