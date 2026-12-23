/* The same uploads into GS memory by the PC's code, which writes each at once, and by the PS3's while the RSX draws
   (gs_core.c up_note), which writes only what is read: run.sh compares what both print, the texels read, the contents
   of pages told apart by their hash, and all of the memory at the end. */
#include "../ps3vu1/core.c"
#undef GsGpu_Enabled
int GsGpu_Enabled(void) { return 0; }

static uint8_t *pool; /* the sources, as a list has them */
#define POOL 0x40000u
static uint32_t seed = 1;

static uint32_t rnd(uint32_t n) {
    seed = seed * 1664525 + 1013904223;
    return (seed >> 8) % n;
}

static void scribble(uint32_t at, uint32_t n) { /* few different contents, and some that differ in one bit */
    uint32_t kind = rnd(5), i;

    for (i = 0; i < n; i++) {
        pool[(at + i) % POOL] = kind == 0 ? 0 : kind == 1 ? 255 : (uint8_t)((i % 256) * kind);
    }
    if (rnd(2)) {
        uint32_t bit = rnd(n * 8);
        pool[(at + bit / 8) % POOL] ^= (uint8_t)(1u << bit % 8);
    }
}

static void upload(void) {
    static const uint8_t formats[8] = {0, 0, 0, 0, 1, 2, 0x13, 0x14};
    uint32_t psm = formats[rnd(8)], bits = (uint32_t)Gs_PsmBits(psm), grid = rnd(4) ? 8 : 1, bw = 1u << rnd(4), bytes, at, part;
    uint32_t bp = 0x1000 + (rnd(2) ? rnd(4) * 32 : rnd(256)), x = rnd(5) * grid, y = rnd(5) * grid, tw = (1 + rnd(16)) * grid, th = (1 + rnd(8)) * grid;

    if (rnd(4) == 0) { /* a palette of 16 colours */
        psm = 0; bits = 32; tw = 8; th = 2; y = rnd(4) * 2;
    }
    at = rnd(64) * 0x400;
    if (rnd(4) == 0) { /* whole pages, of a few pictures that come again and again */
        psm = 0; bits = 32; bp = 0x1000 + rnd(8) * 32; bw = 2; tw = 64u << rnd(2); th = 32u << rnd(2); at = rnd(4) * 0x400;
        x = rnd(2) * (128 - tw); y = rnd(2) * 32;
    }
    bytes = (tw * th * bits / 8 + 15) & ~15u;
    reg_write(0x50, (uint64_t)(bp | (uint64_t)bw << 16 | (uint64_t)psm << 24) << 32);
    reg_write(0x51, (uint64_t)(x | y << 16) << 32);
    reg_write(0x52, tw | (uint64_t)th << 32);
    reg_write(0x53, 0);
    part = rnd(8) == 0 && bits != 24 && bytes > 32 ? 16 : bytes; /* cut in two by the end of a DMA block */
    transfer_data(pool + at, part);
    if (part != bytes) {
        transfer_data(pool + at + part, bytes - part);
    }
}

int main(void) {
    static uint32_t hashes[4096];
    uint32_t count = 0, step, i;
    uint64_t all = 0;

    tables_init();
    pool = (uint8_t *)(((uintptr_t)mmap((void *)0x30000000, POOL + 0x20000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0)));
    for (i = 0; i < POOL + 0x20000; i++) {
        pool[i] = (uint8_t)(i * 7 + (i >> 9));
    }
#if defined(PORT_PS3)
    sGpu = 1;
    sUpInList = 1;
#endif
    for (step = 0; step < 60000; step++) {
        uint32_t what = rnd(100);

        if (what < 60) {
            upload();
        } else if (what < 85) { /* which of the contents seen so far a page has */
            uint32_t page = 0x80 + rnd(16), h;

#if !defined(PORT_PS3)
            gGsPageGen[page]++; /* (the PC's upload that starts inside a page does not say that it goes on in the next) */
#endif
            h = Gs_PageHash(page);
            for (i = 0; i < count && hashes[i] != h; i++) {
            }
            if (i == count && count < 4096) {
                hashes[count++] = h;
            }
            printf("page %x: content %u\n", page, i);
        } else if (what < 87) { /* a texture through its palette */
            static uint32_t palette[256], out[256 * 256];
            uint32_t psm = rnd(2) ? 0x13 : 0x14, bp = 0x1000 + rnd(300), bw = rnd(5), tw = 8u << rnd(6), th = 8u << rnd(6), sum = 0;

            for (i = 0; i < 256; i++) {
                palette[i] = i * 0x01030507u;
            }
#if defined(PORT_PS3)
            Gs_DecodeIndexed(bp, bw, psm, tw, th, palette, out, tw * 4);
#else
            for (i = 0; i < tw * th; i++) {
                out[i] = palette[Gs_VramRead(bp, bw, psm, i % tw, i / tw)];
            }
#endif
            for (i = 0; i < tw * th; i++) {
                sum = sum * 31 + out[i];
            }
            printf("texture %ux%u: %08x\n", tw, th, sum);
        } else if (what < 97) {
            static const uint8_t formats[6] = {0, 1, 2, 0x13, 0x14, 0x1B};
            uint32_t psm = formats[rnd(6)], bp = 0x1000 + rnd(300), bw = 1u << rnd(3), x = rnd(64), y = rnd(64), sum = 0;

            for (i = 0; i < 20; i++) {
                sum = sum * 31 + Gs_VramRead(bp, bw, psm, x + i, y);
            }
            printf("%08x\n", sum);
        } else { /* the list ends, and its data is the game's again */
#if defined(PORT_PS3)
            up_settle();
#endif
            for (i = 0; i < 8; i++) {
                uint32_t n = 256u << rnd(6);
                scribble(rnd(POOL / 256) * 256, n);
            }
        }
    }
#if defined(PORT_PS3)
    up_settle();
#endif
    for (i = 0; i < 1u << 20; i++) {
        all = (all ^ sVram[i]) * 1099511628211ull;
    }
    printf("%u contents, memory %016llx\n", count, (unsigned long long)all);
    return 0;
}
