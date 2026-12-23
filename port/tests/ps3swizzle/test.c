/* rsx_swizzle.h against the order written bit by bit. gcc -O2 test.c && ./a.out */
#include <stdio.h>
#include <stdlib.h>
#include "../../ps3/rsx_swizzle.h"

static uint32_t place(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    uint32_t at = 0, bit = 1;
    for (; w > 1 || h > 1; ) {
        if (w > 1) { at |= (x & 1) ? bit : 0; x >>= 1; w >>= 1; bit <<= 1; }
        if (h > 1) { at |= (y & 1) ? bit : 0; y >>= 1; h >>= 1; bit <<= 1; }
    }
    return at;
}

int main(void) {
    static uint32_t from[512 * 512], to[512 * 512 + 1];
    uint32_t w, h, x, y, sizes = 0;

    for (w = 1; w <= 512; w <<= 1) {
        for (h = 1; h <= 512; h <<= 1, sizes++) {
            uint32_t pitch = w < 4 ? 4 : w;
            if (pitch * h > 512 * 512) continue;
            for (y = 0; y < h; y++) for (x = 0; x < w; x++) from[y * pitch + x] = y << 16 | x;
            to[w * h] = 0xDEADBEEF;
            swizzle(to, from, w, h, pitch);
            for (y = 0; y < h; y++) for (x = 0; x < w; x++) {
                if (to[place(x, y, w, h)] != (y << 16 | x)) { printf("BAD %ux%u at %u,%u\n", w, h, x, y); return 1; }
            }
            if (to[w * h] != 0xDEADBEEF) { printf("BAD %ux%u: past its end\n", w, h); return 1; }
        }
    }
    printf("OK: %u sizes\n", sizes);
    return 0;
}
