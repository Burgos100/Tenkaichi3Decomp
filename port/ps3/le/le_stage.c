/*
 * Stage files (0x171-0x197 one screen, 0x198-0x1BE split screen) and the stage-change scene (0x1BF, 0x1C0).
 *
 * The tables of a stage point into each other and share records, so the file is walked twice: the first pass only
 * reads it and notes in a map which words to swap and how, the second one swaps them. A record reached by two
 * pointers is noted twice and swapped once; an offset outside the file, a misaligned one, or a word asked for in
 * two ways leaves the file untouched.
 *
 * Left little-endian, for their own readers:
 *   - texture files (entries 6, 0xA, 0xB, 0xE, 0x12, 0x14, 0x15; the one inside the stage object; every third
 *     entry of the animation table; entry 3 of the transition): Res_RelocateOffsets converts their headers;
 *   - pixel and CLUT packets of the textures of entry 0xD and of the transition's model (sent with Dma_AddRefLe).
 */
#include <stdlib.h>
#include "le.h"

/* One byte of the map per 32-bit word of the file. */
#define W32 1    /* one 32-bit value */
#define W16_0 2  /* a 16-bit value in the first half */
#define W16_1 4  /* a 16-bit value in the second half */
#define W64_0 8  /* first word of a 64-bit value */
#define W64_1 16 /* its second word */
#define VIF 32   /* besides W32: a checked VIF stream starts here */

typedef struct Conv {
    uint8_t *file;
    uint32_t size;
    uint8_t *map;
    int bad;
} Conv;

/* Returns 1 when count records of stride bytes lie inside the file, else 0 and the file is rejected. */
static int inside(Conv *c, uint32_t at, uint32_t count, uint32_t stride) {
    if (c->bad || (at & 1) || at > c->size || count > (c->size - at) / stride) {
        c->bad = 1;
        return 0;
    }
    return 1;
}

static uint32_t r32(Conv *c, uint32_t at) { return inside(c, at, 1, 4) ? Le_32(c->file + at) : 0; }
static uint32_t r16(Conv *c, uint32_t at) { return inside(c, at, 1, 2) ? Le_16(c->file + at) : 0; }

/* Position of a word offset counted from base. */
static uint32_t at_words(Conv *c, uint32_t base, uint32_t ofs) {
    if (ofs > c->size / 4) {
        c->bad = 1;
        return base;
    }
    return base + ofs * 4;
}

/* Position of a byte offset counted from base. */
static uint32_t at_bytes(Conv *c, uint32_t base, uint32_t ofs) {
    if (ofs > c->size) {
        c->bad = 1;
        return base;
    }
    return base + ofs;
}

static void note(Conv *c, uint32_t at, uint8_t how, uint8_t mayShare) {
    uint8_t *m = &c->map[at / 4];
    if (*m & ~(how | mayShare)) c->bad = 1;
    *m |= how;
}

static void n32(Conv *c, uint32_t at, uint32_t count) {
    uint32_t i;
    if (!inside(c, at, count, 4)) return;
    if (at & 3) c->bad = 1;
    else for (i = 0; i < count; i++) note(c, at + i * 4, W32, 0);
}

static void n16(Conv *c, uint32_t at, uint32_t count) {
    uint32_t i;
    if (!inside(c, at, count, 2)) return;
    for (i = 0; i < count; i++, at += 2) note(c, at, at & 2 ? W16_1 : W16_0, W16_0 | W16_1);
}

static void n64(Conv *c, uint32_t at) {
    if (!inside(c, at, 1, 8)) return;
    if (at & 7) { c->bad = 1; return; }
    note(c, at, W64_0, 0);
    note(c, at + 4, W64_1, 0);
}

/* A mesh for VU1: a DMA RET tag, its qwc quadwords of VIF data (from the tag's third word on) and an END quadword.
   All its words are 32-bit as long as it holds nothing but NOP, MSCNT and UNPACK V4-32; anything else is refused. */
static void vif_stream(Conv *c, uint32_t at) {
    uint32_t tag = r32(c, at), qwc = tag & 0xFFFF, p = at + 8, end = at + 16 + qwc * 16;
    if (!inside(c, at, qwc + 2, 16)) return;
    if (c->map[at / 4] & VIF) return; /* meshes are reached by several lists */
    if ((at & 15) || tag != (0x60000000 | qwc) || r32(c, end) != 0x70000000) c->bad = 1;
    while (p < end && !c->bad) {
        uint32_t code = r32(c, p), num = code >> 16 & 0xFF;
        p += 4;
        if (code >> 24 == 0x6C) p += (num ? num : 256) * 16;
        else if (code >> 24 != 0x00 && code >> 24 != 0x17) c->bad = 1;
    }
    if (p != end) c->bad = 1;
    n32(c, at, (qwc + 2) * 4);
    c->map[at / 4] |= VIF;
}

/* ---- the stage object (entry 1): offsets are words from its start (src/sys/gfxm_e_d.c) ---- */

/* StgMMesh: visIdx, bytes, the VIF chain and the debris node's matrix (a node of the c table). */
static void mesh(Conv *c, uint32_t base, uint32_t at) {
    n16(c, at, 1);
    n32(c, at + 8, 2);
    vif_stream(c, at_words(c, base, r32(c, at + 8)));
}

/* StgMPart: count, flags, mesh list, node, sphere. */
static void part(Conv *c, uint32_t base, uint32_t at) {
    uint32_t count = r16(c, at), list = at_words(c, base, r32(c, at + 4)), i;
    n16(c, at, 2);
    n32(c, at + 4, 7);
    n32(c, list, count);
    for (i = 0; i < count && !c->bad; i++) mesh(c, base, at_words(c, base, r32(c, list + i * 4)));
}

/* A list of part offsets; 0 and -1 are empty places. */
static void part_list(Conv *c, uint32_t base, uint32_t ofs, uint32_t count) {
    uint32_t list = at_words(c, base, ofs), i;
    n32(c, list, count);
    for (i = 0; i < count && !c->bad; i++) {
        uint32_t p = r32(c, list + i * 4);
        if (p != 0 && p != 0xFFFFFFFFu) part(c, base, at_words(c, base, p));
    }
}

/* ColMesh (include/battle/col_a.h) with the box behind it. Zones and objects share them. */
static void col_mesh(Conv *c, uint32_t base, uint32_t ofs) {
    uint32_t at = at_words(c, base, ofs), nodes, polys, vtx, polyAt, top = 0, i, k;
    if (ofs == 0 || !inside(c, at, 12, 4) || c->map[at / 4] != 0) return;
    nodes = r32(c, at);
    polys = r32(c, at + 4);
    polyAt = at_words(c, base, r32(c, at + 0x10));
    vtx = at_words(c, base, r32(c, at + 0x14));
    n32(c, at, 12);
    if (!inside(c, polyAt, polys, 0x20)) return;
    for (i = 0; i < polys; i++) {
        for (k = 0; k < 3; k++) {
            uint32_t v = r32(c, polyAt + i * 0x20 + 4 + k * 4);
            if (v >= top) top = v + 1;
        }
    }
    n32(c, polyAt, polys * 8);
    if (inside(c, vtx, top, 0x10)) n32(c, vtx, top * 4);
    vtx = at_words(c, base, r32(c, at + 0xC));
    if (inside(c, vtx, nodes, 0x20)) n32(c, vtx, nodes * 8);
}

/* Node of the culling tree; its children are never shared. */
static void octree(Conv *c, uint32_t base, uint32_t ofs) {
    uint32_t at = at_words(c, base, ofs), i;
    if (ofs == 0 || !inside(c, at, 16, 4)) return;
    if (c->map[at / 4] != 0) { c->bad = 1; return; }
    n32(c, at, 16);
    part_list(c, base, r32(c, at + 0x3C), r32(c, at + 0x38));
    for (i = 0; i < 8 && !c->bad; i++) octree(c, base, r32(c, at + 4 + i * 4));
}

static void stage_object(Conv *c, uint32_t base) {
    uint32_t count, at, i, k, n, p;

    if (r32(c, base) != 0x12) c->bad = 1;
    n32(c, base, 24);

    count = r32(c, base + 0x10); /* texture animations: flags, count, texture numbers, 2 words */
    at = at_words(c, base, r32(c, base + 0x14));
    if (!inside(c, at, count, 0x10)) return;
    for (i = 0; i < count; i++, at += 0x10) {
        n16(c, at, 2);
        n32(c, at + 4, 3);
        n32(c, at_words(c, base, r32(c, at + 4)), r16(c, at + 2));
    }

    count = r32(c, base + 0x18); /* draw groups -> materials -> meshes */
    at = at_words(c, base, r32(c, base + 0x1C));
    if (!inside(c, at, count, 8)) return;
    for (i = 0; i < count; i++, at += 8) {
        uint32_t mats = r16(c, at + 2), mat = at_words(c, base, r32(c, at + 4));
        n16(c, at, 2);
        n32(c, at + 4, 1);
        for (k = 0; k < mats && !c->bad; k++, mat += 0x10) {
            n16(c, mat, 2);
            n32(c, mat + 4, 2);
            n16(c, mat + 0xC, 2);
            n = r16(c, mat + 2);
            p = at_words(c, base, r32(c, mat + 4));
            for (; n != 0 && !c->bad; n--, p += 0x10) mesh(c, base, p);
        }
    }

    count = r32(c, base + 0x20); /* lists of parts */
    at = at_words(c, base, r32(c, base + 0x24));
    if (!inside(c, at, count, 8)) return;
    for (i = 0; i < count; i++, at += 8) {
        n = r32(c, at);
        p = at_words(c, base, r32(c, at + 4));
        n32(c, at, 2);
        for (; n != 0 && !c->bad; n--, p += 0x20) part(c, base, p);
    }

    count = r32(c, base + 0x30); /* transform nodes and their keys */
    at = at_words(c, base, r32(c, base + 0x34));
    if (!inside(c, at, count, 0x50)) return;
    for (i = 0; i < count; i++, at += 0x50) {
        n32(c, at, 20);
        n = r32(c, at + 0x40);
        p = at_words(c, base, r32(c, at + 0x44));
        if (inside(c, p, n, 0x20)) n32(c, p, n * 8);
    }

    count = r32(c, base + 0x38); /* zones: neighbours, collision mesh, collision of the objects */
    at = at_words(c, base, r32(c, base + 0x3C));
    if (!inside(c, at, count, 0x40)) return;
    for (i = 0; i < count; i++, at += 0x40) {
        n32(c, at, 16);
        n32(c, at_words(c, base, r32(c, at + 0xC)), r32(c, at + 8));
        col_mesh(c, base, r32(c, at + 4));
        n = r32(c, at + 0x14);
        p = at_words(c, base, r32(c, at + 0x18));
        for (; n != 0 && !c->bad; n--, p += 0x10) {
            n32(c, p, 4);
            col_mesh(c, base, r32(c, p + 8));
        }
    }

    n32(c, at_words(c, base, r32(c, base + 0x40)), 3); /* radius, top, bottom */

    count = r32(c, base + 0x44); /* destructible objects: 6 parts and the debris */
    at = at_words(c, base, r32(c, base + 0x48));
    if (!inside(c, at, count, 0x50)) return;
    for (i = 0; i < count; i++, at += 0x50) {
        n32(c, at, 20);
        for (k = 0; k < 6 && !c->bad; k++) {
            p = r32(c, at + 0xC + k * 4);
            if (p != 0) part(c, base, at_words(c, base, p));
        }
        part_list(c, base, r32(c, at + 0x28), r32(c, at + 0x24));
    }

    octree(c, base, r32(c, base + 0x50));
}

/* ---- the other entries: offsets are bytes from the entry's start ---- */

/* Parameter block (StgDataA, include/battle/stg_a.h): (count, offset) of 20 lists. */
static void parameters(Conv *c, uint32_t base) {
    /* Per list: record size, 32-bit words from the start of the record, 16-bit values at +0x14. The rest is bytes. */
    static const struct { uint8_t size, words, halves; } list[20] = {
        {0x40, 16, 0}, {0x10, 4, 0}, {0x20, 8, 0}, {0x10, 4, 0},  /* objects, environment, lights, points */
        {0x20, 8, 0}, {0x20, 8, 0}, {0x20, 8, 0},                 /* placements */
        {0x10, 1, 0}, {0xC, 2, 0}, {0x10, 1, 0},                  /* depth tint, glare, fog */
        {0x20, 5, 1}, {0x18, 5, 2}, {0x18, 1, 1},                 /* surface, weather, ground dust */
        {4, 1, 0},                                                /* flags (STG_FLAG_*) */
        {1, 0, 0}, {1, 0, 0}, {1, 0, 0},                          /* light colours, tint, no reader */
        {8, 1, 0}, {4, 1, 0}, {0x18, 1, 0},                       /* water, no reader, haze */
    };
    uint32_t i, n;
    if (r32(c, base) != 0x4450414D) c->bad = 1; /* "MAPD" */
    n32(c, base, 42);
    for (i = 0; i < 20 && !c->bad; i++) {
        uint32_t at = at_bytes(c, base, r32(c, base + 0xC + i * 8));
        n = r32(c, base + 8 + i * 8);
        if (!inside(c, at, n, list[i].size)) return;
        for (; n != 0; n--, at += list[i].size) {
            n32(c, at, list[i].words);
            n16(c, at + 0x14, list[i].halves);
            if (i == 12) n32(c, at + 0xC, 2);  /* EftGndDustStage: speed, unk54 */
            if (i == 19) n32(c, at + 0x14, 1); /* StgHazeParam: follow */
        }
    }
}

/* Camera animation "CMAn" (DemoCamAnim, include/battle/btl_demo_cam.h). */
static void camera(Conv *c, uint32_t base) {
    uint32_t at = at_bytes(c, base, r32(c, base + 8)), n = r32(c, base + 0xC), k, p;
    if (r32(c, base) != 0x6E414D43) c->bad = 1;
    n32(c, base, 9);
    n32(c, at_bytes(c, base, r32(c, base + 0x18)), 8); /* the pose before any channel */
    for (; n != 0 && !c->bad; n--, at += 0x10) {
        n32(c, at, 4);
        k = r32(c, at + 8);
        p = at_bytes(c, base, r32(c, at + 4));
        if (inside(c, p, k, 0x20)) n32(c, p, k * 8);
    }
}

/* Sheet that scrolls over the ground: 4 numbers, then an EftMeshData (include/battle/eft_ad.h). */
static void scroll_sheet(Conv *c, uint32_t base) {
    uint32_t m = base + 0x10, groups = r32(c, m + 4), i, tris = 0, top = 0, at, k;
    n32(c, base, 8);
    if (!inside(c, m + 0x10, groups, 0x10)) return;
    n32(c, m + 0x10, groups * 4);
    for (i = 0; i < groups; i++) {
        uint32_t n = r32(c, m + 0x10 + i * 0x10), first = r32(c, m + 0x18 + i * 0x10);
        if (n > c->size || first > c->size) { c->bad = 1; return; }
        if (first + n > tris) tris = first + n;
    }
    at = at_bytes(c, m, r32(c, m + 8));
    if (!inside(c, at, tris, 0x10)) return;
    n32(c, at, tris * 4);
    for (i = 0; i < tris; i++) {
        for (k = 0; k < 3; k++) {
            uint32_t v = r32(c, at + i * 0x10 + k * 4);
            if (v >= top) top = v + 1;
        }
    }
    at = at_bytes(c, m, r32(c, m + 0xC));
    if (inside(c, at, top, 0x30)) n32(c, at, top * 12);
}

/* Texture records of a surface file or of the transition's model: a TexEntry whose offsets are in bytes. */
static void texture_records(Conv *c, uint32_t base, uint32_t at, uint32_t count) {
    for (; count != 0 && !c->bad; count--, at += 0x40) {
        n32(c, at, 10);
        n64(c, at + 0x30); /* TEX0 */
        at_bytes(c, base, r32(c, at));
        at_bytes(c, base, r32(c, at + 4));
    }
}

/* Animated surfaces: EftSurfParam, then an EftSurfFile (include/battle/eft_c.h). */
static void surfaces(Conv *c, uint32_t base) {
    uint32_t f = base + 0x40, at, n, k, p;
    if (r32(c, f + 4) != 4) c->bad = 1; /* version */
    n32(c, base, 24);
    texture_records(c, f, at_bytes(c, f, r32(c, f + 0x14)), r32(c, f + 0x10));
    n = r32(c, f + 0x18);
    at = at_bytes(c, f, r32(c, f + 0x1C));
    for (; n != 0 && !c->bad; n--, at += 0x60) {
        n32(c, at, 24);
        k = r32(c, at + 4);
        p = at_bytes(c, f, r32(c, at + 8));
        if (inside(c, p, k, 0x90)) n32(c, p, k * 36);
    }
}

/* Way points of the AI (StgNavData, include/battle/eft_det_b.h). */
static void way_points(Conv *c, uint32_t base) {
    uint32_t n = r32(c, base + 4), at = base + 0x10;
    if (r32(c, base) != 1) c->bad = 1;
    n32(c, base, 4);
    for (; n != 0 && !c->bad; n--, at += 0x30) {
        n32(c, at, 8);
        n16(c, at + 0x20, 8);
    }
}

/* "MEF0": geysers, smoke, steam: 6 floats, then 3, 2 or 1 16-bit numbers and bytes. */
static void emitters(Conv *c, uint32_t base) {
    uint32_t i, n, at;
    if (r32(c, base) != 0x3046454D) c->bad = 1;
    n32(c, base, 8);
    for (i = 0; i < 3 && !c->bad; i++) {
        at = at_bytes(c, base, r32(c, base + 0xC + i * 8));
        for (n = r32(c, base + 8 + i * 8); n != 0 && !c->bad; n--, at += 0x30) {
            n32(c, at, 6);
            n16(c, at + 0x18, 3 - i);
        }
    }
}

/* Path table "EVPp" (StgPathTable, include/battle/stg_a.h). */
static void paths(Conv *c, uint32_t base) {
    uint32_t n = r32(c, base + 8), at = at_bytes(c, base, r32(c, base + 0xC)), k, p;
    if (r32(c, base) != 0x70505645) c->bad = 1;
    n32(c, base, 5);
    for (; n != 0 && !c->bad; n--, at += 0x10) {
        n32(c, at, 4);
        p = at_bytes(c, base, r32(c, at + 4));
        for (k = r32(c, at); k != 0 && !c->bad; k--, p += 0x30) n32(c, p, 12);
    }
}

/* Animation table "EPCK" (StgOfsTable): per animation a texture file, a node list and its key tracks. */
static void animations(Conv *c, uint32_t base) {
    uint32_t count = r32(c, base + 8), i, node, track, last, size, keys;
    if (r32(c, base) != 0x4B435045 || count % 3 != 0) c->bad = 1;
    n32(c, base, 4);
    n32(c, base + 0x10, count);
    for (i = 0; i < count && !c->bad; i += 3) {
        uint32_t model = at_bytes(c, base, r32(c, base + 0x14 + i * 4));
        track = at_bytes(c, base, r32(c, base + 0x18 + i * 4));
        n32(c, model, 1);
        node = at_bytes(c, model, r32(c, model));
        do { /* Vu1Node and Vu1Track (include/sys/vu1_packet.h) go in step */
            size = r32(c, node);
            last = r32(c, node + 8);
            if (size < 0xF0 || !inside(c, node, size, 1)) c->bad = 1;
            n32(c, node, 0xF0 / 4);
            if (r32(c, node + 0xC) != 0) {
                if (size < 0x110 || (r32(c, node + 0xF0) & 0xFFFF) > (size - 0x110) / 16) c->bad = 1;
                vif_stream(c, node + 0xF0);
            }
            keys = r16(c, track + 0xA);
            n16(c, track + 0xA, 2); /* keys, length in frames */
            n32(c, track + 0x10, keys * 8);
            node += size;
            track += 0x10 + keys * 0x20;
        } while (!last && !c->bad);
    }
}

/* Model of the stage-change scene (EftBurstModel, include/battle/eft_d.h). */
static void burst_model(Conv *c, uint32_t base) {
    uint32_t n = r32(c, base + 4), at = at_bytes(c, base, r32(c, base + 8)), i, k;
    n32(c, base, 6);
    texture_records(c, base, at_bytes(c, base, r32(c, base + 0x10)), r32(c, base + 0xC));
    for (; n != 0 && !c->bad; n--, at += 0x18) {
        uint32_t tris = r16(c, at + 0x14), tri = at_bytes(c, base, r32(c, at + 0xC)), top = 0;
        n32(c, at, 5);
        n16(c, at + 0x14, 2);
        n16(c, tri, tris * 15); /* EftBurstTri is all 16-bit, the colours too */
        for (i = 0; i < tris; i++) {
            for (k = 0; k < 3; k++) {
                uint32_t v = r16(c, tri + i * 0x1E + k * 2);
                if (v >= top) top = v + 1;
            }
        }
        n16(c, at_bytes(c, base, r32(c, at + 8)), top * 3);
    }
}

static void apply(Conv *c) {
    uint32_t i, words = c->size / 4;
    for (i = 0; i < words; i++) {
        uint8_t *p = c->file + i * 4, m = c->map[i];
        if (m == 0) continue;
        if (m & W32) Le_Swap(p, 4, 1);
        if (m & W16_0) Le_Swap(p, 2, 1);
        if (m & W16_1) Le_Swap(p + 2, 2, 1);
        if (m & W64_0) Le_Swap(p, 8, 1);
    }
}

int Le_ConvertStage(int id, uint8_t *file, uint32_t size) {
    static void (*const stage[0x19])(Conv *, uint32_t) = {
        [1] = stage_object, [2] = parameters, [3] = camera, [4] = camera, [5] = camera, [7] = scroll_sheet,
        [9] = animations, [0xD] = surfaces, [0x10] = way_points, [0x13] = emitters, [0x18] = paths,
    };
    static void (*const change[4])(Conv *, uint32_t) = { [1] = camera, [2] = burst_model };
    int isStage = id < 0x1BF;
    uint32_t entries = isStage ? 0x19 : 3, i, at, end;
    Conv c;

    c.file = file;
    c.size = size;
    c.bad = 0;
    if (size < (entries + 2) * 4 || Le_32(file) != entries) return 0;
    c.map = calloc(1, size / 4 + 1);
    if (c.map == NULL) return 0;
    n32(&c, 0, entries + 2); /* the pack's header: entry count, start of each entry, end */
    for (i = 1; i <= entries && !c.bad; i++) {
        at = r32(&c, i * 4);
        end = r32(&c, i * 4 + 4);
        if (at > end || end > size || (at & 3)) c.bad = 1;
        if (at == end || c.bad) continue;
        if (!isStage && change[i] != NULL) change[i](&c, at);
        if (!isStage || i > 0x18) continue;
        if (stage[i] != NULL) stage[i](&c, at);
        if (i == 0x16) n32(&c, at, 4);  /* boundary colour */
        if (i == 0x17) n32(&c, at, 15); /* EftBoundParam */
    }
    if (!c.bad) apply(&c);
    free(c.map);
    return !c.bad;
}
