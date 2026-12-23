/*
 * The PS3 build's hardware floats against the PC's integer routines (softfloat_ps2.c), bit for bit: game.c through the
 * build's own pipeline, the vector library's primitives (port/ps3/ps2float.h) and the square root of plat_libm.c.
 * Every pair of the edge values, then random ones. run.sh runs it under qemu, whose float unit obeys the rounding mode.
 *   test exact|fast [millions]     fast: an addition or subtraction may be one unit off in the last place
 * Numbers no operation of the PS2 gives (exponent 255, denormals) and results under 2^-126 (0 on the PS2) are counted
 * apart: there the float unit may differ.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "port/vu0_a.h"
#include "../../ps3/ps2float.h"

float t_add(float, float), t_sub(float, float), t_mul(float, float), t_div(float, float), t_mul_add(float, float, float);
float t_from_int(int), t_from_unsigned(unsigned), Port_sqrtf(float), __ieee754_sqrtf(float), newlib_sqrtf(float);
int t_int(float), t_order(float, float);
unsigned t_unsigned(float);
uint32_t __addsf3(uint32_t, uint32_t), __subsf3(uint32_t, uint32_t), __mulsf3(uint32_t, uint32_t), __divsf3(uint32_t, uint32_t);
uint32_t __fixunssfsi(uint32_t), __floatsisf(int32_t), __floatunsisf(uint32_t);
int32_t __fixsfsi(uint32_t);
int __ltsf2(uint32_t, uint32_t);

#define ODD(u) ((((u) >> 23 & 0xFF) == 0 && ((u) & 0x7FFFFF) != 0) || ((u) >> 23 & 0xFF) == 255)
enum { ADD, SUB, MUL, DIV, MUL_ADD, INT, UNSIGNED, FROM_INT, FROM_UNSIGNED, ORDER, VU_ADD, VU_SUB, VU_MUL, VU_DIV, VU_SQRT, VU_ITOF, VU_LESS, SQRT, KINDS };
static const char *const kNames[KINDS] = {"a + b", "a - b", "a * b", "a / b", "a * b + c", "(int)a", "(unsigned)a", "(float)int", "(float)unsigned",
                                          "comparisons", "vu add", "vu sub", "vu mul", "vu div", "vu sqrt", "vu itof", "vu less", "sqrtf"};
static struct { unsigned long done, bad, unit, odd, oddBad; } sSum[KINDS];
static int sFast;

static void check(int kind, uint32_t a, uint32_t b, uint32_t got, uint32_t want, int odd) {
    int unit = kind <= SUB || kind == MUL_ADD ? sFast && (got - want == 1 || want - got == 1) : 0;
    if (odd) {
        sSum[kind].odd++;
        sSum[kind].oddBad += got != want;
        return;
    }
    sSum[kind].done++;
    sSum[kind].unit += unit;
    if (got != want && !unit && sSum[kind].bad++ < 5) {
        printf("%s: %08x %08x gives %08x, expected %08x\n", kNames[kind], a, b, got, want);
    }
}

/* results under 2^-126: 0 of either sign in the software, a denormal (or 2^-126, rounded up) in the float unit */
#define SMALL(got, want) (((want) & 0x7FFFFFFF) == 0 && ((got) & 0x7FFFFFFF) - 1 < 0x800000)
#define RESULT(kind, f, w) do { uint32_t got = sf_bits(f), want = (w); check(kind, a, b, got, want, odd || SMALL(got, want)); } while (0)

static void two(uint32_t a, uint32_t b) {
    float x = sf_float(a), y = sf_float(b);
    int odd = ODD(a) || ODD(b), l = __ltsf2(a, b), order = l < 0 ? 0x0B : l > 0 ? 0x38 : 0x16;
    uint32_t product = __mulsf3(a, b);

    RESULT(ADD, t_add(x, y), __addsf3(a, b));
    RESULT(SUB, t_sub(x, y), __subsf3(a, b));
    RESULT(MUL, t_mul(x, y), product);
    RESULT(DIV, t_div(x, y), __divsf3(a, b));
    if ((product & 0x7FFFFFFF) != 0) {
        RESULT(MUL_ADD, t_mul_add(x, y, y), __addsf3(product, b));
    }
    check(ORDER, a, b, (uint32_t)t_order(x, y), (uint32_t)order, odd);
    RESULT(VU_ADD, sf_float(Sf_AddBits(a, b)), RefVu0_AddBits(a, b));
    RESULT(VU_SUB, sf_float(Sf_SubBits(a, b)), RefVu0_SubBits(a, b));
    RESULT(VU_MUL, sf_float(Sf_MulBits(a, b)), RefVu0_MulBits(a, b));
    RESULT(VU_DIV, sf_float(Sf_DivBits(a, b)), RefVu0_DivBits(a, b));
    check(VU_LESS, a, b, Sf_LtBits(a, b), RefVu0_LtBits(a, b), odd);
}

static void one(uint32_t a) {
    float x = sf_float(a), root;
    uint32_t b = 0;
    int odd = ODD(a);

    check(INT, a, 0, t_int(x), __fixsfsi(a), odd);
    check(UNSIGNED, a, 0, t_unsigned(x), __fixunssfsi(a), odd);
    check(FROM_INT, a, 0, sf_bits(t_from_int(a)), __floatsisf(a), 0);
    check(FROM_UNSIGNED, a, 0, sf_bits(t_from_unsigned(a)), __floatunsisf(a), 0);
    check(VU_ITOF, a, a & 12, Sf_ItofBits(a, a & 12), RefVu0_ItofBits(a, a & 12), 0);
    RESULT(VU_SQRT, sf_float(Sf_SqrtBits(a)), RefVu0_SqrtBits(a));
    /* newlib's own routine, compiled for the float unit: rounding to nearest it finds 1 - 1e-30 and 1 + 1e-30 to be
       1, as on the PS2, and takes the same way */
    __asm__ volatile("mtfsb0 31");
    root = (int32_t)a < 0 && a << 1 != 0 ? 0x1.fffffep127f : newlib_sqrtf(x);
    __asm__ volatile("mtfsb1 31");
    RESULT(SQRT, __ieee754_sqrtf(x), sf_bits(root));
}

static uint32_t rnd(void) { return (uint32_t)rand() << 16 ^ (uint32_t)rand() << 4 ^ (uint32_t)rand() >> 12; }

int main(int argc, char **argv) {
    static uint32_t edge[2000];
    static const int kExp[] = {1, 2, 24, 63, 90, 102, 103, 104, 125, 126, 127, 128, 129, 149, 150, 151, 152, 157, 158, 159, 160, 191, 253, 254};
    static const uint32_t kMant[] = {0, 1, 2, 0x3FFFFF, 0x400000, 0x400001, 0x555555, 0x7FFFFE, 0x7FFFFF};
    long i, k, n = 0, millions = argc > 2 ? atol(argv[2]) : 20;
    unsigned long bad = 0;

    sFast = strcmp(argv[1], "fast") == 0;
    __asm__ volatile("mtfsb1 31");
    if (__subsf3(0x3F800000, sf_bits(1e-30f)) != 0x3F800000 || __addsf3(0x3F800000, sf_bits(1e-30f)) != 0x3F800000) {
        printf("1 -+ 1e-30 is not 1: the square root's reference does not hold\n");
        return 1;
    }
    for (i = 0; i < 2; i++) {
        uint32_t sign = (uint32_t)i << 31;
        edge[n++] = sign;                /* 0 */
        edge[n++] = sign | 1;            /* denormals */
        edge[n++] = sign | 0x7FFFFF;
        edge[n++] = sign | 0x7F800000;   /* exponent 255 */
        edge[n++] = sign | 0x7FFFFFFF;
        for (k = 0; k < (long)(sizeof(kExp) / sizeof(kExp[0]) * 9); k++) {
            edge[n++] = sign | (uint32_t)kExp[k / 9] << 23 | kMant[k % 9];
        }
    }
    for (i = 0; i < n; i++) {
        one(edge[i]);
        for (k = 0; k < n; k++) {
            two(edge[i], edge[k]);
        }
    }
    for (i = 0; i < 70; i++) { /* the integers' edges */
        one((1u << (i & 31)) - 1 + i / 32), one(0u - (1u << (i & 31)) + i / 32);
    }
    for (i = 0; i < millions * 1000000; i++) {
        uint32_t a = rnd(), b = rnd();
        if (i & 1) { /* half of them near each other, where additions have something to cut */
            b = (b & 0x807FFFFF) | ((a >> 23 & 0xFF) + b % 61 - 30 & 0xFF) << 23;
        }
        two(a, b);
        one(a);
    }
    for (i = 0; i < KINDS; i++) {
        printf("%-16s %10lu checked, %lu wrong", kNames[i], sSum[i].done, sSum[i].bad);
        if (sSum[i].unit) {
            printf(", %lu one unit off", sSum[i].unit);
        }
        printf("; outside the PS2's range %lu, %lu of them different\n", sSum[i].odd, sSum[i].oddBad);
        bad += sSum[i].bad;
    }
    puts(bad ? "WRONG" : "OK");
    return bad != 0;
}
