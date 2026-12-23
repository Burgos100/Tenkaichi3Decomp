/* The same VIF1 lists on both byte orders. Built for x86-64 as the PC program and for big-endian ppc64 with PORT_PS3
   (run.sh), it prints a hash of everything VIF1 leaves in the vertex unit and of what the unit sends on (GIF packets,
   the shaders' vertices and constants); run.sh compares the two texts. Words are hashed by value, GIF data as the
   PS2's bytes.

   A list is written the way the game has it in memory on each machine: 32-bit words in the host's order (the streams of
   the disc's files too: they are turned word by word on loading, as load() does here), a DIRECT packet's doublewords in
   the host's order, and the pixel packets of the disc's files (Dma_AddRefLe) little-endian.

     test_vu1 <vutext.bin> [<file> <offset> <program: 0 or 4>]...
   vutext.bin: scripts/vuasm.py's output. A file with an offset: a vertex stream of a model (0) or a stage (4). */
#include <sys/mman.h>
#define Gs_Gif test_gif
#include "../../src/gs/gs_vu1.c"
#undef Gs_Gif
void Gs_Gif(const uint8_t *p, uint32_t qwc, int le);
void Test_Chain(uint32_t tadr);

#define ARENA 0x30000000u /* clear of both programs, and an address walk_chain takes (below 0x40000000) */
#define ARENA_SIZE 0x4000000u

static uint8_t *w;         /* where the list being written goes on */
static int disc;           /* write little-endian: a pixel packet of a file */
static uint64_t hash;
static int gpu, drawn, kicked;
static int apart; /* the head of a batch by itself, as in the files (retained()) */
static uint32_t seed = 1;

static void mix(const uint32_t *v, uint32_t n) {
    for (; n != 0; n--) {
        hash = (hash ^ *v++) * 1099511628211ull;
    }
}

static uint32_t rnd(uint32_t n) {
    seed = seed * 1664525 + 1013904223;
    return (seed >> 8) % n;
}

static uint32_t rnd32(void) { /* (never two rnd() in one expression: their order is the compiler's) */
    uint32_t hi = rnd(1 << 16);
    return hi << 16 | rnd(1 << 16);
}

static void put(uint64_t v, int bytes) { /* one element, in the order of what is being written */
    int i, big = __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__ && !disc;
    for (i = 0; i < bytes; i++) {
        w[i] = (uint8_t)(v >> 8 * (big ? bytes - 1 - i : i));
    }
    w += bytes;
}
#define W(v) put((uint32_t)(v), 4)

static void turn(uint8_t *p, uint8_t *end) { /* the PS2's words -> the host's */
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    for (; p < end; p += 4) {
        *(uint32_t *)p = __builtin_bswap32(*(uint32_t *)p);
    }
#endif
}

static void f32(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    W(u);
}

static void quad(uint32_t a, uint32_t b, uint32_t c, uint32_t d) { W(a); W(b); W(c); W(d); }

/* ---- what gs_vu1.c hands on */

void test_gif(const uint8_t *p, uint32_t qwc, int le) {
    uint32_t i, v;
    for (i = 0; i < qwc * 16; i += 4) {
        v = p[i] | p[i + 1] << 8 | p[i + 2] << 16 | (uint32_t)p[i + 3] << 24;
        mix(&v, 1);
    }
    kicked += qwc; /* (not the calls: a long packet goes in parts on one of them) */
#if defined(PORT_PS3)
    if (!le) { printf("GIF data in the host's order\n"); }
    if (apart) { Gs_Gif(p, qwc, le); } /* (its registers count there) */
#endif
}

int GsGpu_Enabled(void) { return gpu; }

#if defined(PORT_PS3)
/* The triangles of each layer in their order, with the registers and constants they are drawn with: strips one by one
   and as the retained meshes join them must give the same. */
static uint64_t tris[5];
static float room[32768][12];
static uint32_t roomUsed, meshDraws;
static int retain;
unsigned gLeLoads;

static void triangles(int layer, int ctx, const float *v, uint32_t count, const float *consts, uint32_t cwords) {
    uint64_t of = hash;
    uint32_t i, reg[4];
    reg[0] = (uint32_t)gGs.prim; reg[1] = (uint32_t)gGs.tex0[ctx]; reg[2] = (uint32_t)(gGs.tex0[ctx] >> 32); reg[3] = (uint32_t)ctx;
    for (i = 0; i + 2 < count; i++, v += 12) {
        if (memcmp(v, v + 12, 48) != 0 && memcmp(v + 12, v + 24, 48) != 0) {
            hash = tris[layer];
            mix(reg, 4);
            mix((const uint32_t *)consts, cwords);
            mix((const uint32_t *)(i & 1 ? v + 12 : v), 12); /* (the corners' order is the side it shows) */
            mix((const uint32_t *)(i & 1 ? v : v + 12), 12);
            mix((const uint32_t *)(v + 24), 12);
            tris[layer] = hash;
        }
    }
    hash = of;
}
float *GsGpu_MeshRoom(uint32_t count, uint32_t *first) {
    *first = roomUsed;
    return retain && roomUsed + count <= 32768 ? room[roomUsed] : NULL;
}
void GsGpu_MeshKeep(uint32_t count) { roomUsed += count; }
void GsGpu_MeshReset(void) { roomUsed = 0; }
void GsGpu_DrawMesh(int layer, int ctx, uint32_t first, uint32_t count, const float *c) {
    meshDraws++;
    triangles(layer < 0 ? 4 : layer, ctx, room[first], count, c, layer < 0 ? 16 : 96);
}
#endif

static void draw(uint32_t kind, int ctx, const float *vertices, uint32_t words, const float *consts, uint32_t cwords) {
    uint32_t v[2];
    v[0] = kind; v[1] = (uint32_t)ctx;
    mix(v, 2);
    mix((const uint32_t *)vertices, words);
    mix((const uint32_t *)consts, cwords);
    drawn++;
#if defined(PORT_PS3)
    if (kind != 6) { triangles((int)kind, ctx, vertices, words / 12, consts, kind == 4 ? 16 : 96); }
#endif
}
void GsGpu_DrawVu0(int layer, int ctx, const float *v, uint32_t count, const float *c) { draw((uint32_t)layer, ctx, v, count * 12, c, 96); }
void GsGpu_DrawVu4(int ctx, const float *v, uint32_t count, const float *c) { draw(4, ctx, v, count * 12, c, 48); }
void GsGpu_DrawVu6(int ctx, const float *v, uint32_t count, const float *c) { draw(6, ctx, v, count * 16, c, 48); }

static void report(const char *what, int n) {
    uint64_t d[14];
    uint32_t v[2];
    int i;
    mix((const uint32_t *)vu.mem, 0x1000);
    mix((const uint32_t *)vu.micro, 0x1000);
    mix(vu.row, 4); mix(vu.col, 4); mix(&vu.mask, 1);
    d[0] = gGs.prim; d[1] = gGs.tex0[0]; d[2] = gGs.tex0[1]; d[3] = gGs.clamp[0]; d[4] = gGs.clamp[1]; d[5] = gGs.alpha[0];
    d[6] = gGs.alpha[1]; d[7] = gGs.tex1[0]; d[8] = gGs.tex1[1]; d[9] = gGs.xyoffset[0]; d[10] = gGs.xyoffset[1];
    d[11] = gGs.fba[0]; d[12] = gGs.texa; d[13] = gGs.scissor[0];
    for (i = 0; i < 14; i++) {
        v[0] = (uint32_t)d[i]; v[1] = (uint32_t)(d[i] >> 32);
        mix(v, 2);
    }
    printf("%s %d: %016llx (%d quadwords, %d draws)\n", what, n, (unsigned long long)hash, kicked, drawn);
    hash = 14695981039346656037ull;
}

/* ---- random lists: every UNPACK format, mask, mode and cycle, uploads, DIRECT data, in blocks of both origins */

static void direct(void) {
    static const uint8_t regs[] = {0x06, 0x07, 0x08, 0x09, 0x42, 0x43, 0x14, 0x15, 0x18, 0x19, 0x4A, 0x3B, 0x40};
    uint32_t n = 1 + rnd(6), i;
    int list = (int)rnd(2);
    W(0x50000000u | (n + 1));
    if (list) { /* REGLIST: two registers in a quadword */
        put(n | 0x8000u | 1ull << 58 | 2ull << 60, 8);
        put(0x98, 8); /* CLAMP_1, CLAMP_2 */
        for (i = 0; i < n * 2; i++) {
            put(rnd32() * 0x100200300ull, 8);
        }
    } else {
        put(n | 0x8000u | 1ull << 60, 8);
        put(0xE, 8);
        for (i = 0; i < n; i++) {
            put(rnd32() * 0x100200300ull, 8);
            put(regs[rnd(sizeof(regs))], 8);
        }
    }
}

static void unpack(uint32_t code, uint32_t num) {
    static const int sizes[4] = {4, 2, 1, 2};
    uint32_t vn = (code >> 2) & 3, vl = code & 3, words, i, elems;
    uint8_t *from;
    i = rnd(1 << 16);
    W(code << 24 | num << 16 | (i & 0xC3FF)); /* relative to TOPS, unsigned, address */
    from = w;
    words = GsVu1_UnpackWords(code, num);
    elems = num * (vl == 3 ? 1 : vn + 1); /* (V4-5: one 16-bit element for all four) */
    disc = 1; /* the elements lie as on the PS2, and then the words are turned */
    for (i = 0; i < elems; i++) {
        put(rnd32(), sizes[vl]);
    }
    disc = 0;
    while (w < from + words * 4) {
        *w++ = 0;
    }
    w = from + words * 4; /* (a write cycle longer than CL takes less data than it writes) */
    turn(from, w);
}

static void cycle(uint32_t cl, uint32_t wl) {
    W(0x01000000u | wl << 8 | cl);
    GsVu1_SetCycle(cl, wl); /* unpack() below asks how much data its command takes */
}

/* Leaves the cycle at 1:1, so that a stream may follow any block. */
static void commands(int n) {
    static const uint8_t formats[] = {0x60, 0x61, 0x62, 0x64, 0x65, 0x66, 0x68, 0x69, 0x6A, 0x6C, 0x6D, 0x6E, 0x6F};
    uint32_t i, k;
    for (; n > 0; n--) {
        switch (rnd(9)) {
        case 0: k = 1 + rnd(4); cycle(k, rnd(2) ? k : 1 + rnd(4)); break;                   /* STCYCL */
        case 1: W(0x05000000u | rnd(4)); break;                                             /* STMOD */
        case 2: W(0x20000000u); W(rnd32()); break;                 /* STMASK */
        case 3: W(rnd(2) ? 0x30000000u : 0x31000000u);                                      /* STROW, STCOL */
                for (i = 0; i < 4; i++) { W(rnd32()); } break;
        case 4: k = 1 + rnd(12); W(0x4A000000u | k << 16 | rnd(2000));                      /* MPG */
                for (i = 0; i < k * 2; i++) { W(rnd32()); } break;
        case 5: direct(); break;
        case 6: cycle(1, 1); W(0x6C000000u | 40 << 16 | (rnd(1 << 16) & 0x83FF));               /* the plain copy */
                for (i = 0; i < 160; i++) { W(rnd32()); } break;
        default: k = formats[rnd(sizeof(formats))]; k |= rnd(2) << 4; unpack(k, 1 + rnd(24)); break;
        }
    }
    cycle(1, 1);
}

/* closes a block that started at `tag` (its two VIF words are written): pads it and gives the tag its count */
static void block_end(uint8_t *tag, uint32_t id, uint32_t addr) {
    uint8_t *end;
    while ((w - tag) & 15) {
        W(0);
    }
    end = w;
    w = tag;
    W(id | (uint32_t)(end - tag - 16) / 16);
    W(addr);
    w = end;
}

static uint8_t *stream(int n) { /* what a CALL leads to; its first VIF code as in the game's streams */
    uint8_t *tag = w;
    uint32_t i, num = 1 + rnd(3);
    w += 8;
    W(0x6C008000u | num << 16);
    for (i = 0; i < num * 4; i++) {
        W(rnd32());
    }
    commands(n);
    block_end(tag, 0x60000000u, 0);
    return tag;
}

static void random_lists(int n) {
    uint8_t *list, *tag, *sub[2], *ref;
    int k;
    w = (uint8_t *)(uintptr_t)ARENA;
    sub[0] = stream(40);
    sub[1] = stream(40);
    ref = w; /* data that a REF marked little-endian leads to (Dma_AddRefLe) */
    disc = 1;
    for (k = 0; k < 10; k++) { direct(); }
    while ((w - ref) & 15) { W(0); }
    disc = 0;
    list = w;
    { /* that REF */
        uint32_t qwc = (uint32_t)(list - ref) / 16;
        quad(0x30000000u | qwc, (uint32_t)(uintptr_t)ref, 0x4C454946u, 0);
    }
    for (k = 0; k < 6; k++) {
        tag = w;
        w += 8;
        W(0x03000000u | rnd(512)); W(0x02000000u | rnd(512));
        commands(5);
        if (rnd(3) != 0) {
            block_end(tag, 0x50000000u, (uint32_t)(uintptr_t)sub[rnd(2)]);
        } else {
            block_end(tag, 0x10000000u, 0);
        }
    }
    quad(0x70000000u, 0, 0, 0);
    Test_Chain((uint32_t)(uintptr_t)list);
    report("random", n);
}

/* ---- the game's programs, by the interpreter and by the shaders' path */

static const uint8_t *text; /* the vertex programs as assembled */

static uint8_t *program(uint32_t from, uint32_t to) { /* as plat_mem.c leaves them on loading: in the host's order */
    uint8_t *at = w;
    for (; from < to; from += 4) {
        W(text[from] | text[from + 1] << 8 | text[from + 2] << 16 | (uint32_t)text[from + 3] << 24);
    }
    return at;
}

static void matrix(float scale, float tx, float ty, float tz, float tw) {
    f32(scale); f32(0.01f); f32(0); f32(0);
    f32(0.02f); f32(scale); f32(0.03f); f32(0);
    f32(0); f32(0.04f); f32(scale); f32(0);
    f32(tx); f32(ty); f32(tz); f32(tw);
}

static float nudge;
/* one batch as model (0), stage (4) and ground shadow (6) files have it */
static void batch(int prog, uint32_t count) {
    uint32_t i, prim = 4 | 1 << 3 | 1 << 4, quads = prog == 0 ? 5 + count * 3 : 3 + count * (prog == 6 ? 4 : 3);
    const uint32_t head = apart ? (prog == 0 ? 5 : 3) : quads;
    W(0x6C008000u | head << 16);
    quad(0x8001, 0x10000000, 0xE, 0);
    quad(0x12345678, 0x20040000 ^ rnd(256), 0x06, 0);
    if (prog == 0) {
        quad(0x9ABCDEF0, 0x20040000 ^ rnd(256), 0x07, 0);
        quad(0x8000 | count, 0x30004000 | prim << 15, 0x412, 0);
    }
    quad(0x8000 | count, 0x30004000 | (prim | (prog == 0 ? 1 << 9 : 0)) << 15, 0x412, 0);
    if (head != quads) { W(0x6C008000u | head | (quads - head) << 16); }
    for (i = 0; i < count; i++) {
        f32((float)rnd(2000) / 100 - 10); f32((float)rnd(2000) / 100 - 10); f32((float)rnd(1000) / 100); f32(prog == 0 ? (float)rnd(5) / 4 : 1.0f);
        f32(0.6f + nudge); f32(0.0f); f32(0.8f); f32(0);
        if (prog == 6) { f32(0.5f); f32(0.25f); f32(1.0f); f32(0); }
        f32((float)rnd(256) / 256); f32((float)rnd(256) / 256); f32(1.0f); f32(0);
    }
}

static void game_list(int prog, const uint8_t *data) { /* data: a stream; NULL: one made here */
    /* the program's packet, how many quadwords of constants, BASE, OFFSET: src/sys/vu1_packet.c */
    static const struct { uint32_t from, to, base, ofst; } P[3] = {
        {0x000, 0x400, 0x22, 0x1EF}, {0xE40, 0x1AD0, 0x8D, 0x1B4}, {0x2850, 0x3680, 0x92, 0x1B2}};
    const int k = prog == 0 ? 0 : prog == 4 ? 1 : 2;
    uint8_t *micro, *list, *tag;
    uint32_t to, i;

    micro = program(P[k].from, P[k].to);
    if (data == NULL) {
        data = tag = w;
        w += 8;
        if (prog != 0) { /* the object's header */
            W(0x6C018000u); quad(0x8001, 0x30000000u | 0x4000u, 0x412, 0); W(0x17000000u);
        }
        for (i = 0; i < 3; i++) {
            batch(prog, 6 + rnd(20));
            W(0x17000000u);
        }
        block_end(tag, 0x60000000u, 0);
    }
    list = w;
    quad(0x30000000u | (P[k].to - P[k].from) / 16, (uint32_t)(uintptr_t)micro, 0, 0);
    tag = w;
    w += 8;
    W(0x05000000u); /* (the random lists leave a mode) */
    W(0x6C000000u | 40 << 16);
    if (prog == 0) {
        matrix(1.0f, 0, 0, 0, 1); matrix(0.9f, 1, 2, 3, 1);
        f32(0); f32(0); f32(0); f32(1); f32(0.5f); f32(0.5f); f32(0.5f); f32(1);
        f32(0.3f); f32(0.1f); f32(0.2f); f32(0); f32(0.1f); f32(0.7f); f32(0.2f); f32(0);
        f32(0.4f); f32(0.1f); f32(0.5f); f32(0); f32(0); f32(0); f32(0); f32(1);
        matrix(20.0f, 2048, 2048, 5000, 30);
        matrix(20.0f, 0, 0, 10, 30);
        for (i = 0; i < 18 * 4; i++) { f32((float)(i % 5) * 32); }
    } else {
        matrix(20.0f, 2048, 2048, 5000, 30);
        matrix(1.0f, 0, 0, 10, 30);
        matrix(1.0f, 0, 0, 0, 1);
        for (i = 0; i < 28 * 4; i++) { f32((float)(i % 5) * 0.25f); }
    }
    W(0x14000000u); W(0x03000000u | P[k].base); W(0x02000000u | P[k].ofst); W(0);
    to = (uint32_t)(uintptr_t)data;
    block_end(tag, 0x50000000u, to);
    quad(0x70000000u, 0, 0, 0);
    Test_Chain((uint32_t)(uintptr_t)list);
}

#if defined(PORT_PS3)
/* What the GIF makes of a program's vertex (PACKED ST, RGBAQ, XYZ2 with "no drawing kick"): against the GS manual's
   layout, because the PC program of today takes these as whole registers. */
static int packed_vertex(void) {
    static const uint32_t q[] = {0x8001, 0x30000000, 0x512, 0, 0x3F000000, 0x3E800000, 0x40000000, 0,
                                 0x11, 0x22, 0x33, 0x44, 0x8010, 0x7020, 0x123456, 0x8000};
    const GsVertex *v = &gGs.vtx[0];
    uint32_t i;
    memset(vu.mem, 0, sizeof(vu.mem));
    memcpy(vu.mem, q, sizeof(q));
    gGs.prim = 3;
    gGs.vcount = 0;
    gGs.xyoffset[0] = gGs.xyoffset[1] = 0x700000008000ull; /* 2048, 1792 */
    for (i = 0; i < 4; i++) {
        uint32_t le[4], c;
        for (c = 0; c < 4; c++) { le[c] = __builtin_bswap32(q[i * 4 + c]); }
        Gs_Gif((const uint8_t *)le, 1, 1);
    }
    if (gGs.vcount != 1 || v->x != 1.0f || v->y != 2.0f || v->z != 0x123456 || v->r != 0x11 || v->g != 0x22 || v->b != 0x33 ||
        v->a != 0x44 || v->s != 0.5f || v->t != 0.25f || v->q != 2.0f) {
        fprintf(stderr, "PACKED vertex: %d, %g %g %g, %x %x %x %x, %g %g %g\n", gGs.vcount, v->x, v->y, (double)v->z, (unsigned)v->r,
                (unsigned)v->g, (unsigned)v->b, (unsigned)v->a, v->s, v->t, v->q);
        return 1;
    }
    return 0;
}
#endif

#if defined(PORT_PS3)
/* Model and stage lists strip by strip and as meshes, a mesh where the one before was: every other one after a file was
   loaded, the rest after a list without it. Then a mesh that something writes in while it is drawn. */
static int retained(void) {
    uint64_t strips[5];
    uint32_t i, was;

    apart = 1;
    for (i = 0; i < 240; i++) {
        was = i < 200 ? seed : 7;
        nudge = i < 220 ? 0.0f : 1.0f;
        for (retain = 0; retain < 2; retain++) {
            seed = was;
            memset(tris, 0, sizeof(tris));
            meshDraws = 0;
            w = (uint8_t *)(uintptr_t)(ARENA + 0x100000 * retain);
            game_list(i < 200 && (i & 2) ? 4 : 0, NULL);
            if (retain == 0) {
                memcpy(strips, tris, sizeof(strips));
                gGsFrame += i < 200 && (i & 1) ? 2 : 1;
                gLeLoads += i < 200 && !(i & 1);
            }
        }
        if ((i < 220 || i > 235) && (memcmp(strips, tris, sizeof(strips)) != 0 || (meshDraws != 0) != (i < 220))) {
            fprintf(stderr, "retained mesh %u: %u draws, %s\n", i, meshDraws, memcmp(strips, tris, sizeof(strips)) ? "other triangles" : "the same triangles");
            return 1;
        }
    }
    return 0;
}
#endif

static uint8_t *load(const char *path, long *size) {
    FILE *f = fopen(path, "rb");
    uint8_t *p = NULL;
    if (f != NULL) {
        fseek(f, 0, SEEK_END);
        *size = ftell(f);
        rewind(f);
        p = malloc((size_t)*size);
        if (fread(p, 1, (size_t)*size, f) != (size_t)*size) { p = NULL; }
        fclose(f);
    }
    return p;
}

int main(int argc, char **argv) {
    long size;
    int i;

    if (mmap((void *)(uintptr_t)ARENA, ARENA_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED ||
        argc < 2 || (text = load(argv[1], &size)) == NULL) {
        fprintf(stderr, "no memory at %x, or no vutext.bin\n", ARENA);
        return 2;
    }
    GsVu1_SetCycle(1, 1);
    for (i = 0; i < 1000; i++) {
        random_lists(i);
    }
    for (gpu = 0; gpu < 2; gpu++) {
        for (i = 0; i < 40; i++) {
            w = (uint8_t *)(uintptr_t)ARENA; game_list(0, NULL); report(gpu ? "shader 0" : "interpreter 0", i);
            w = (uint8_t *)(uintptr_t)ARENA; game_list(4, NULL); report(gpu ? "shader 4" : "interpreter 4", i);
            w = (uint8_t *)(uintptr_t)ARENA; game_list(6, NULL); report(gpu ? "shader 6" : "interpreter 6", i);
        }
        for (i = 2; i + 2 < argc; i += 3) {
            long off = strtol(argv[i + 1], NULL, 0);
            uint8_t *file = load(argv[i], &size);
            if (file == NULL) { return 2; }
            memcpy((void *)(uintptr_t)ARENA, file, (size_t)size);
            turn((uint8_t *)(uintptr_t)ARENA, (uint8_t *)(uintptr_t)ARENA + (size & ~3l));
            free(file);
            w = (uint8_t *)(uintptr_t)(ARENA + (((uint32_t)size + 15) & ~15u));
            game_list(atoi(argv[i + 2]), (const uint8_t *)(uintptr_t)(ARENA + (uint32_t)off));
            report(gpu ? "shader, file" : "interpreter, file", i / 3);
        }
    }
#if defined(PORT_PS3)
    return packed_vertex() || retained();
#else
    return 0;
#endif
}
