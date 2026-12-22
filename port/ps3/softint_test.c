/*
 * Checks the soft-float conversions (ps3softint.c, and those of port/src/plat_libm.c and softfloat_ps2.c next to
 * them) against this machine's float unit: every edge case, then random numbers. Not part of the build. On a PC:
 *   gcc -O2 -frounding-math -fno-builtin -ffunction-sections -Wl,--gc-sections -DREF_VU0_EXTERN_ARITH -Iinclude \
 *       -Iport/src port/ps3/softint_test.c port/ps3/ps3softint.c port/src/plat_libm.c port/src/softfloat_ps2.c \
 *       src/port/vu0_a.c -lm -o /tmp/softint_test && /tmp/softint_test
 * Big-endian, with the build's own objects in place of the sources: powerpc64-linux-gnu-gcc -mabi=elfv1 -static
 * -Wl,--unresolved-symbols=ignore-all (they are ELFv1 too), run by qemu-ppc64 -cpu power8.
 */
#include <fenv.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

uint32_t __floatsisf(int32_t v), __floatunsisf(uint32_t v), __floatdisf(int64_t v), __floatundisf(uint64_t v);
uint64_t __floatsidf(int32_t v), __floatunsidf(uint32_t v), __floatdidf(int64_t v), __floatundidf(uint64_t v);
int32_t __fixsfsi(uint32_t a), __fixdfsi(uint64_t a);
uint32_t __fixunssfsi(uint32_t a), __fixunsdfsi(uint64_t a);
int64_t __fixsfdi(uint32_t a), __fixdfdi(uint64_t a);
uint64_t __fixunssfdi(uint32_t a), __fixunsdfdi(uint64_t a);
uint64_t __extendsfdf2(uint32_t a);
uint32_t __truncdfsf2(uint64_t a);

static long sBad, sDone;

static void check(const char *name, uint64_t in, uint64_t got, uint64_t want) {
    sDone++;
    if (got != want && sBad++ < 20) {
        printf("%s(%016llx) = %016llx, expected %016llx\n", name, (unsigned long long)in, (unsigned long long)got,
               (unsigned long long)want);
    }
}

static uint32_t sf_bits(float x) { uint32_t v; memcpy(&v, &x, 4); return v; }
static uint64_t df_bits(double x) { uint64_t v; memcpy(&v, &x, 8); return v; }

static void from_int(uint64_t v) {
    volatile int64_t s = (int64_t)v;
    volatile uint64_t u = v;
    volatile int32_t s32 = (int32_t)v;
    volatile uint32_t u32 = (uint32_t)v;
    volatile float fs, fu, fs32, fu32;

    fesetround(FE_TOWARDZERO);
    fs = (float)s, fu = (float)u, fs32 = (float)s32;
    fu32 = s32 < 0 ? fs32 + 0x1p32f : fs32; /* what the PS2's compiler emits for an unsigned number */
    fesetround(FE_TONEAREST);
    check("__floatdisf", v, __floatdisf((int64_t)v), sf_bits(fs));
    check("__floatundisf", v, __floatundisf(v), v >> 32 ? sf_bits(fu) : sf_bits(fu32));
    check("__floatsisf", v, __floatsisf(s32), sf_bits(fs32));
    check("__floatunsisf", v, __floatunsisf(u32), sf_bits(fu32));
    check("__floatdidf", v, __floatdidf((int64_t)v), df_bits((double)s));
    check("__floatundidf", v, __floatundidf(v), df_bits((double)u));
    check("__floatsidf", v, __floatsidf(s32), df_bits((double)s32));
    check("__floatunsidf", v, __floatunsidf(u32), df_bits((double)u32));
    /* a 32-bit number must not depend on which of the two routines the compiler calls */
    check("__floatdisf, __floatsisf", v, __floatdisf(s32), __floatsisf(s32));
    check("__floatundisf, __floatunsisf", v, __floatundisf(u32), __floatunsisf(u32));
}

/* The C cast where C defines it, the nearest limit elsewhere. */
#define TO_INT(type, x, low, high, min, max) ((x) < (low) ? (min) : (x) >= (high) ? (max) : (type)(x))

/* neg: the sign bit, which decides for a NaN pattern (an ordinary large number on the PS2). */
static int64_t want_s64(double x, int neg) {
    return x != x ? (neg ? INT64_MIN : INT64_MAX) : TO_INT(int64_t, x, -0x1p63, 0x1p63, INT64_MIN, INT64_MAX);
}
static uint64_t want_u64(double x, int neg) {
    return x != x ? (neg ? 0 : UINT64_MAX) : TO_INT(uint64_t, x, 0.0, 0x1p64, 0, UINT64_MAX);
}

static void from_sf(uint32_t a) {
    int neg = a >> 31;
    float x;

    memcpy(&x, &a, 4);
    check("__fixsfdi", a, (uint64_t)__fixsfdi(a), (uint64_t)want_s64(x, neg));
    check("__fixunssfdi", a, __fixunssfdi(a), want_u64(x, neg));
    if (x == x) {
        check("__fixsfsi", a, (uint32_t)__fixsfsi(a),
              (uint32_t)TO_INT(int32_t, x, -0x1p31f, 0x1p31f, INT32_MIN, INT32_MAX));
        check("__extendsfdf2", a, __extendsfdf2(a), df_bits((double)x));
    }
    if (x >= 0.0f && x < 0x1p32f) {
        check("__fixunssfsi", a, __fixunssfsi(a), (uint32_t)x);
    }
}

static void from_df(uint64_t a) {
    int neg = a >> 63;
    double x;

    memcpy(&x, &a, 8);
    check("__fixdfdi", a, (uint64_t)__fixdfdi(a), (uint64_t)want_s64(x, neg));
    check("__fixunsdfdi", a, __fixunsdfdi(a), want_u64(x, neg));
    if (x == x) {
        volatile float f = (float)x;
        check("__truncdfsf2", a, __truncdfsf2(a), sf_bits(f));
    }
    if (x > -0x1p31 - 1 && x < 0x1p31) {
        check("__fixdfsi", a, (uint32_t)__fixdfsi(a), (uint32_t)(int32_t)x);
    }
    if (x >= 0.0 && x < 0x1p32) {
        check("__fixunsdfsi", a, __fixunsdfsi(a), (uint32_t)x);
    }
}

static uint64_t rnd(void) { /* xorshift64* */
    static uint64_t x = 0x9E3779B97F4A7C15ull;

    x ^= x >> 12, x ^= x << 25, x ^= x >> 27;
    return x * 0x2545F4914F6CDD1Dull;
}

int main(void) {
    static const uint64_t mant[] = {0, 1, 2, 3, 0x3FFFFF, 0x400000, 0x7FFFFE, 0x7FFFFF};
    int i, j, k;
    long n;

    for (i = 0; i < 64; i++) { /* powers of two, their neighbours and the halves between two floats / doubles */
        for (j = 0; j < 64; j++) {
            for (k = -2; k <= 2; k++) {
                from_int((1ull << i) + (1ull << j) + (uint64_t)(int64_t)k);
                from_int(-((1ull << i) + (1ull << j) + (uint64_t)(int64_t)k));
                from_int((1ull << i) - (1ull << j) + (uint64_t)(int64_t)k);
            }
        }
    }
    for (k = -300; k <= 300; k++) { /* around 0, INT64_MAX / INT64_MIN and the 32-bit limits */
        from_int((uint64_t)(int64_t)k), from_int((1ull << 63) + (uint64_t)(int64_t)k);
        from_int((1ull << 31) + (uint64_t)(int64_t)k), from_int((1ull << 32) + (uint64_t)(int64_t)k);
    }
    for (i = 0; i < 512; i++) { /* every sign and exponent: zero, denormals, infinities and NaN patterns too */
        for (j = 0; j < 8; j++) {
            from_sf((uint32_t)i << 23 | (uint32_t)mant[j]);
        }
    }
    for (i = 0; i < 4096; i++) {
        for (j = 0; j < 8; j++) {
            from_df((uint64_t)i << 52 | mant[j]), from_df((uint64_t)i << 52 | mant[j] << 29);
            from_df((uint64_t)i << 52 | (0xFFFFFFFFFFFFFull - mant[j]));
        }
    }
    for (n = 0; n < 5000000; n++) {
        uint64_t v = rnd(), w = rnd();

        from_int(v >> (w & 63)), from_int(-(v >> (w & 63)));
        from_sf((uint32_t)v);
        from_sf((uint32_t)(v & 0x807FFFFF) | (uint32_t)(120 + (w >> 8) % 80) << 23); /* around the integers */
        from_df(v);
        from_df((v & 0x800FFFFFFFFFFFFFull) | (1016 + (w >> 8) % 80) << 52);
    }
    printf("%ld checks, %ld wrong\n", sDone, sBad);
    return sBad != 0;
}
