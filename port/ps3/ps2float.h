/* The PS2's arithmetic on the PPU's float unit, for the vector library (src/port/vu0_a.c, vu0_b.c): what
   softfloat_ps2_inl.h gives the software build. The PPU rounds toward zero while the game runs (Port_GameEnter), and
   then a VU0 add, multiply, divide and square root are the PPU's own, bit for bit. Not reproduced: operands with
   exponent 255 (numbers on the PS2, infinity here) and results under 2^-126 (0 on the PS2). None comes up in a fight
   (docs/ps3/float.md). The game's own arithmetic is in port/tools/ps3.py; test: port/tests/ps3float. */
#ifndef PORT_PS2FLOAT_H
#define PORT_PS2FLOAT_H
#include <stdint.h>

static inline float sf_float(uint32_t u) { float f; __builtin_memcpy(&f, &u, 4); return f; }
static inline uint32_t sf_bits(float f) { uint32_t u; __builtin_memcpy(&u, &f, 4); return u; }

#define mode(which) 1 /* (not the plain rounding: mtx_apply then does without plat_fastvec.c) */

static inline uint32_t Sf_AddBits(uint32_t a, uint32_t b) { return sf_bits(sf_float(a) + sf_float(b)); }
static inline uint32_t Sf_SubBits(uint32_t a, uint32_t b) { return sf_bits(sf_float(a) - sf_float(b)); }
static inline uint32_t Sf_MulBits(uint32_t a, uint32_t b) { return sf_bits(sf_float(a) * sf_float(b)); }

/* x / 0 is infinity or NaN: the software routine has the PS2's answer. */
static inline uint32_t Sf_DivBits(uint32_t a, uint32_t b) {
    float q = sf_float(a) / sf_float(b);

    return __builtin_expect(__builtin_fabsf(q) <= 0x1.fffffep127f, 1) ? sf_bits(q) : RefVu0_DivBits(a, b);
}

static inline uint32_t Sf_SqrtBits(uint32_t a) {
    float r;

    __asm__("fsqrts %0,%1" : "=f"(r) : "f"(__builtin_fabsf(sf_float(a))));
    return sf_bits(r);
}

static inline uint32_t Sf_ItofBits(int32_t v, int fracBits) {
    return sf_bits((float)v * (1.0f / (float)(1 << fracBits)));
}

static inline int Sf_LtBits(uint32_t a, uint32_t b) { return sf_float(a) < sf_float(b); }

#endif
