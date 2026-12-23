/* port/ps3/ps3memcpy.c: every size to 400 at every two alignments, two million at random, and moves down over itself. */
#include <stdio.h>
#include <stdlib.h>
#define memcpy ps3_memcpy
#include "../../ps3/ps3memcpy.c"
#undef memcpy

#define ROOM 9000
static uint8_t from[ROOM] __attribute__((aligned(16))), to[ROOM] __attribute__((aligned(16))), want[ROOM];

static uint32_t rnd(void) {
    static uint32_t x = 2463534242u;
    x ^= x << 13, x ^= x >> 17, x ^= x << 5;
    return x;
}

static void one(uint8_t *space, uint32_t d, const uint8_t *s, uint32_t n) {
    uint32_t i, a = d < 32 ? 0 : d - 32, b = d + n + 32;
    for (i = a; i < b; i++) {
        want[i] = space[i];
    }
    for (i = 0; i < n; i++) {
        want[d + i] = s[i];
    }
    if (ps3_memcpy(space + d, s, n) != space + d) {
        printf("wrong result\n"), exit(1);
    }
    for (i = a; i < b; i++) {
        if (space[i] != want[i]) {
            printf("%u bytes from %u to %u: byte %u\n", n, (unsigned)((uintptr_t)s & 15), d & 15, i), exit(1);
        }
    }
}

int main(void) {
    uint32_t i, n, d, s;
    for (i = 0; i < ROOM; i++) {
        from[i] = (uint8_t)rnd(), to[i] = (uint8_t)rnd();
    }
    for (n = 0; n <= 400; n++) {
        for (d = 0; d < 16; d++) {
            for (s = 0; s < 16; s++) {
                one(to, 32 + d, from + s, n);
                from[rnd() % 500] = (uint8_t)rnd();
            }
        }
    }
    for (i = 0; i < 2000000; i++) {
        n = i % 100 == 0 ? rnd() % 4096 : rnd() % 300;
        one(to, 32 + rnd() % 4000, from + rnd() % 4000, n);
        from[rnd() % ROOM] = (uint8_t)rnd();
    }
    for (i = 0; i < 500000; i++) { /* (`want` is made before, from bytes not yet written over) */
        d = 32 + rnd() % 300, s = d + 1 + rnd() % 200, n = rnd() % 1000;
        one(to, d, to + s, n);
    }
    printf("memcpy: 102656 + 2000000 + 500000 cases, all right\n");
    return 0;
}
