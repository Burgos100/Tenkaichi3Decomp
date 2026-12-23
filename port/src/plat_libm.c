/*
 * The only file of the PC build compiled with the host's float unit. It bridges the software-float game code
 * (floats as 32-bit patterns, doubles as 64-bit patterns, both in integer registers) to:
 *   - the few C maths functions that are not built from the PS2's library sources (see below);
 *   - double arithmetic, which is IEEE software arithmetic on the PS2 too, so the host's is the same.
 * Every function takes and returns integers, so the two calling conventions cannot be confused.
 */
#include <math.h>
#include <stdint.h>
#include <string.h>

static float f(uint32_t u) { float x; __builtin_memcpy(&x, &u, 4); return x; }
static uint32_t u(float x) { uint32_t v; __builtin_memcpy(&v, &x, 4); return v; }
static double d(uint64_t v) { double x; __builtin_memcpy(&x, &v, 8); return x; }
static uint64_t q(double x) { uint64_t v; __builtin_memcpy(&v, &x, 8); return v; }

#ifdef PORT_PS3_FPU /* the PS3 build that passes floats in the float unit's registers (BT3_FLOAT, port/ps3/env.sh) */
/* The console's library expects rounding to nearest; the game's thread rounds toward zero (Port_GameEnter). */
static double nearest(void) { double was; __asm__ volatile("mffs %0\n\tmtfsb0 31" : "=f"(was)); return was; }
static void back(double was) { __asm__ volatile("mtfsf 0xff,%0" : : "f"(was)); }

#define F1(name) float Port_##name(float a) { double was = nearest(); a = name(a); back(was); return a; }
#define F2(name) float Port_##name(float a, float b) { double was = nearest(); a = name(a, b); back(was); return a; }
#define D1(name) double Port_##name(double a) { double was = nearest(); a = name(a); back(was); return a; }

/* In place of newlib's ef_sqrt.c, which works bit by bit; its result is the root rounded to nearest. */
float __ieee754_sqrtf(float x) {
    if (x > 0) {
        __asm__("mtfsb0 31\n\tfsqrts %0,%0\n\tmtfsb1 31" : "+f"(x));
        return x;
    }
    return x == 0 ? x : f(0x7F7FFFFF); /* (0 / 0 on the PS2) */
}
#else
#define F1(name) uint32_t Port_##name(uint32_t a) { return u(name(f(a))); }
#define F2(name) uint32_t Port_##name(uint32_t a, uint32_t b) { return u(name(f(a), f(b))); }
#define D1(name) uint64_t Port_##name(uint64_t a) { return q(name(d(a))); }
#endif
/* sinf, cosf, tanf, asinf, acosf, atanf, atan2f, sqrtf, powf, floorf, fabsf are the PS2's own (newlib 1.10.0,
   port/third_party/newlib_libm, compiled with software float). What is left here is not called by the simulation. */
F1(ceilf) F1(expf) F1(logf)
F2(fmodf)
#ifdef __PPU__ /* PORT_PS3: port_libm.h renames these there only */
F2(fminf) F2(fmaxf)
D1(sqrt) D1(floor) D1(ceil)
#endif

/* pow: called once by the game, by the replay list for its slot number (src/menu/menu_za_d.c). It went to the host's
   own, which takes its arguments in the float unit: the list divided by whatever came back, often 0, and the game
   stopped with an arithmetic fault when the list was opened to save or load a replay. */
#ifdef PORT_PS3_FPU
double Port_pow(double a, double b) { double was = nearest(); a = pow(a, b); back(was); return a; }
#else
uint64_t Port_pow(uint64_t a, uint64_t b) { return q(pow(d(a), d(b))); }
#endif

uint64_t __adddf3(uint64_t a, uint64_t b) { return q(d(a) + d(b)); }
uint64_t __subdf3(uint64_t a, uint64_t b) { return q(d(a) - d(b)); }
uint64_t __muldf3(uint64_t a, uint64_t b) { return q(d(a) * d(b)); }
uint64_t __divdf3(uint64_t a, uint64_t b) { return q(d(a) / d(b)); }
uint64_t __negdf2(uint64_t a) { return a ^ 0x8000000000000000ull; }
uint64_t __extendsfdf2(uint32_t a) { return q((double)f(a)); }
uint32_t __truncdfsf2(uint64_t a) { return u((float)d(a)); }
int32_t __fixdfsi(uint64_t a) { return (int32_t)d(a); }
uint32_t __fixunsdfsi(uint64_t a) { return (uint32_t)d(a); }
uint64_t __floatsidf(int32_t v) { return q((double)v); }
#ifdef __PPU__ /* PORT_PS3, which halbuild.sh does not define here: ppu-gcc's soft-float callers sign-extend v */
uint64_t __floatunsidf(uint64_t v) { return q((double)(uint32_t)v); }
#else
uint64_t __floatunsidf(uint32_t v) { return q((double)v); }
#endif
/* clang's soft-float code asks for this one for a 64-bit -> float/double cast. It used to be a diagnostic
   placeholder returning 0, which silently dropped every GS XYOFFSET from vertex coordinates (and would
   distort any other 64-bit-to-float conversion in the game). */
uint64_t __floatundidf(uint64_t v) { return q((double)v); }
static int dcmp(uint64_t a, uint64_t b) { return d(a) < d(b) ? -1 : d(a) > d(b) ? 1 : 0; }
int __eqdf2(uint64_t a, uint64_t b) { return dcmp(a, b); }
int __nedf2(uint64_t a, uint64_t b) { return dcmp(a, b); }
int __ltdf2(uint64_t a, uint64_t b) { return dcmp(a, b); }
int __ledf2(uint64_t a, uint64_t b) { return dcmp(a, b); }
int __gtdf2(uint64_t a, uint64_t b) { return dcmp(a, b); }
int __gedf2(uint64_t a, uint64_t b) { return dcmp(a, b); }
int __unorddf2(uint64_t a, uint64_t b) { return d(a) != d(a) || d(b) != d(b); } /* clang asks for it; gcc does not */
