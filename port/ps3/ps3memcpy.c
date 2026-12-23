/*
 * memcpy with the PPU's vector unit, in place of the C library's, which goes byte by byte, with a microcoded shift for
 * each, as soon as the two addresses are not both a multiple of 8: the display lists' vertices start 4 bytes into a
 * quadword as often as not. Forward, with every source byte read before it can be written over when dst < src.
 */
#include <altivec.h>
#include <stddef.h>
#include <stdint.h>

typedef __vector unsigned char V;
typedef uint32_t __attribute__((may_alias)) W;

void *memcpy(void *restrict dst, const void *restrict src, size_t n) {
    uint8_t *d = dst;
    const uint8_t *s = src;

    if (n >= 16) {
        n -= -(uintptr_t)d & 15;
        if ((((uintptr_t)d | (uintptr_t)s) & 3) == 0) {
            for (; ((uintptr_t)d & 15) != 0; d += 4, s += 4) {
                *(W *)d = *(const W *)s;
            }
        } else {
            for (; ((uintptr_t)d & 15) != 0; d++, s++) {
                *d = *s;
            }
        }
        if (((uintptr_t)s & 15) == 0) {
            for (; n >= 128; n -= 128, d += 128, s += 128) {
                V v0, v1, v2, v3, v4, v5, v6, v7;
                __builtin_prefetch(s + 512);
                v0 = vec_ld(0, s), v1 = vec_ld(16, s), v2 = vec_ld(32, s), v3 = vec_ld(48, s);
                v4 = vec_ld(64, s), v5 = vec_ld(80, s), v6 = vec_ld(96, s), v7 = vec_ld(112, s);
                vec_st(v0, 0, d), vec_st(v1, 16, d), vec_st(v2, 32, d), vec_st(v3, 48, d);
                vec_st(v4, 64, d), vec_st(v5, 80, d), vec_st(v6, 96, d), vec_st(v7, 112, d);
            }
            for (; n >= 16; n -= 16, d += 16, s += 16) {
                vec_st(vec_ld(0, s), 0, d);
            }
        } else if (n >= 16) {
            V p = vec_lvsl(0, s), a = vec_ld(0, s);
            for (; n >= 128; n -= 128, d += 128, s += 128) {
                V v0, v1, v2, v3, v4, v5, v6, v7;
                __builtin_prefetch(s + 512);
                v0 = vec_ld(16, s), v1 = vec_ld(32, s), v2 = vec_ld(48, s), v3 = vec_ld(64, s);
                v4 = vec_ld(80, s), v5 = vec_ld(96, s), v6 = vec_ld(112, s), v7 = vec_ld(128, s);
                a = vec_perm(a, v0, p), v0 = vec_perm(v0, v1, p), v1 = vec_perm(v1, v2, p), v2 = vec_perm(v2, v3, p);
                v3 = vec_perm(v3, v4, p), v4 = vec_perm(v4, v5, p), v5 = vec_perm(v5, v6, p), v6 = vec_perm(v6, v7, p);
                vec_st(a, 0, d), vec_st(v0, 16, d), vec_st(v1, 32, d), vec_st(v2, 48, d);
                vec_st(v3, 64, d), vec_st(v4, 80, d), vec_st(v5, 96, d), vec_st(v6, 112, d);
                a = v7;
            }
            for (; n >= 16; n -= 16, d += 16, s += 16) {
                V b = vec_ld(16, s);
                vec_st(vec_perm(a, b, p), 0, d);
                a = b;
            }
        }
    }
    if ((((uintptr_t)d | (uintptr_t)s) & 3) == 0) {
        for (; n >= 4; n -= 4, d += 4, s += 4) {
            *(W *)d = *(const W *)s;
        }
    }
    for (; n != 0; n--) {
        *d++ = *s++;
    }
    return dst;
}
