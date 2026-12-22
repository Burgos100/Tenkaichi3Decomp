/*
 * The 64-bit integer <-> float conversions of the soft-float code. libgcc is no source for them here: it has no
 * __floatdisf, __floatundisf, __floatdidf, __fixsfdi or __fixdfdi at all, and its __fixunssfdi / __fixunsdfdi take
 * their argument in f1, while both llc's and ppu-gcc's soft-float code pass every float as its bit pattern in a
 * general register. So the whole family is here (__floatundidf is in plat_libm.c), and nothing links by accident.
 * Bit arithmetic only: a cast in this file would be compiled into a call to the very routine it is in.
 *
 * To single precision the result is truncated, like the PS2's cvt.s.w (__floatsisf, softfloat_ps2.c). It has to be:
 * llc turns the (float)i of a 32-bit loop counter it keeps in 64 bits into a call to __floatdisf / __floatundisf, so
 * any other rounding would make the game's arithmetic depend on the optimiser. Doubles are IEEE software arithmetic
 * on the PS2 too: rounded to nearest.
 * To integer: truncated; out of range gives the nearest limit, as cvt.w.s does (exponent 255 is a large number).
 * Test: port/ps3/softint_test.c.
 */
#include <stdint.h>

uint32_t __floatunsisf(uint32_t v); /* softfloat_ps2.c */
uint64_t __floatundidf(uint64_t v); /* plat_libm.c */

static uint32_t truncated(uint64_t v) {
    int n;

    if (v == 0) {
        return 0;
    }
    n = __builtin_clzll(v);
    return (uint32_t)(127 + 63 - n) << 23 | ((uint32_t)(v << n >> 40) & 0x7FFFFF);
}

uint32_t __floatdisf(int64_t v) {
    return v < 0 ? truncated(-(uint64_t)v) | 0x80000000u : truncated(v);
}

/* the 32-bit numbers as the PS2's compiler converts them, which is not a truncation from 2^31 on */
uint32_t __floatundisf(uint64_t v) {
    return v >> 32 ? truncated(v) : __floatunsisf(v);
}

uint64_t __floatdidf(int64_t v) {
    return v < 0 ? __floatundidf(-(uint64_t)v) | 1ull << 63 : __floatundidf(v);
}

/* The integer part of a number of exponent e, its mantissa m with the leading 1 in bit 63. */
static uint64_t int_part(int e, uint64_t m) {
    return e < 0 ? 0 : e > 63 ? UINT64_MAX : m >> (63 - e);
}

static uint64_t int_part_sf(uint32_t a) {
    return int_part((int)(a >> 23 & 0xFF) - 127, (uint64_t)(a << 8 | 0x80000000u) << 32);
}

static uint64_t int_part_df(uint64_t a) {
    return int_part((int)(a >> 52 & 0x7FF) - 1023, a << 11 | 1ull << 63);
}

static int64_t with_sign(int negative, uint64_t u) {
    if (u > INT64_MAX) {
        return negative ? INT64_MIN : INT64_MAX;
    }
    return negative ? -(int64_t)u : (int64_t)u;
}

int64_t __fixsfdi(uint32_t a) { return with_sign(a >> 31, int_part_sf(a)); }
int64_t __fixdfdi(uint64_t a) { return with_sign(a >> 63, int_part_df(a)); }
/* below zero C leaves the result undefined: 0, the nearest limit */
uint64_t __fixunssfdi(uint32_t a) { return a >> 31 ? 0 : int_part_sf(a); }
uint64_t __fixunsdfdi(uint64_t a) { return a >> 63 ? 0 : int_part_df(a); }
