#include <string.h>
#include "le.h"

/*
 * Fighter files: per character (0x590 + chara * 10) eight models, the packed motions (+8) and the effect packs
 * (+9); and the battle objects (0xD1C..), which are models with fewer entries. All are a table of u32: word 0 the
 * count n, words 1..n + 1 the entries' byte offsets (the last one is the end); an entry without length is absent.
 *
 * Left as they are on the disc, for whoever reads them:
 *  - texture files (model entries 1 and 0xC..0x11, the effect packs'): Res_RelocateOffsets converts their tables;
 *  - packed motions: Le_ConvertAnim, after Bpe_Decode.
 *
 * Every function runs twice: with go == 0 it only checks, with go == 1 it swaps. So a rejected file is untouched.
 */

#define MODEL_ENTRIES 252

typedef struct {
    uint16_t ofs;
    uint8_t width;
    uint8_t count;
} Field;

static int fits(uint32_t ofs, uint32_t len, uint32_t size) {
    return ofs <= size && len <= size - ofs;
}

static void swap(void *p, uint32_t width, uint32_t count, int go) {
    if (go) Le_Swap(p, width, count);
}

/* Records of stride bytes, as many as fit and at most max, all with the same fields. */
static int conv_records(uint8_t *p, uint32_t size, uint32_t stride, uint32_t max, const Field *f, int n, int go) {
    uint32_t i;
    int k;
    if (size < stride) return 0;
    for (i = 0; i < max && (i + 1) * stride <= size; i++) {
        for (k = 0; k < n; k++) swap(p + i * stride + f[k].ofs, f[k].width, f[k].count, go);
    }
    return 1;
}
#define RECORDS(stride, max, f) conv_records(p, size, stride, max, f, sizeof(f) / sizeof(f[0]), go)

/* A VIF chain: a DMA RET tag (0x60000000 | qwc, 0, two VIF codes), qwc quadwords and an END quadword. All of them on
   the disc (35893) hold only NOP, MSCNT and UNPACK V4-32, so that every word is 32 bits wide. */
static int conv_chain(uint8_t *p, uint32_t size, int go) {
    uint32_t words, i, code, num;
    if (size < 0x20 || Le_32(p) >> 16 != 0x6000) return 0;
    words = ((Le_32(p) & 0xFFFF) + 1) * 4;
    if (!fits(words * 4, 0x10, size) || Le_32(p + words * 4) != 0x70000000) return 0;
    for (i = 2; i < words;) {
        code = Le_32(p + i++ * 4);
        num = code >> 16 & 0xFF;
        if (code >> 24 == 0x6C) i += (num ? num : 256) * 4;
        else if (code >> 24 != 0 && code >> 24 != 0x17) return 0;
    }
    if (i != words) return 0;
    swap(p, 4, words + 4, go);
    return 1;
}

/* Entry 2, BobjBodyData: 0x10 bytes, then parts of 0x1D0 until the one with bit 0 set. Words throughout. */
static int conv_body(uint8_t *p, uint32_t size, int go) {
    uint32_t ofs = 0x10, last;
    do {
        if (!fits(ofs, 0x1D0, size)) return 0;
        last = Le_32(p + ofs) & 1;
        swap(p + ofs, 4, 0x1D0 / 4, go);
        ofs += 0x1D0;
    } while (!last);
    swap(p, 4, 4, go);
    return 1;
}

/* Entry 3, ObjMdlFile ("pmdl"): header, mesh / bone records, seam section. */
static int conv_model(uint8_t *p, uint32_t size, int go) {
    uint32_t ofs, seam, last, next, mesh, vtx, tri, vtxOfs, triOfs, i;
    if (size < 0x80 || memcmp(p, "pmdl", 4) != 0) return 0;
    ofs = Le_32(p + 0x6C);
    seam = Le_32(p + 0x70);
    do {
        uint8_t *r = p + ofs;
        if (ofs < 0x80 || (ofs & 15) != 0 || !fits(ofs, 0x40, size)) return 0;
        next = Le_32(r);
        last = Le_16(r + 6);
        mesh = Le_16(r + 8);
        if (next < (mesh ? 0x60u : 0x40u) || !fits(ofs, next, size)) return 0;
        if (mesh && !conv_chain(r + 0x60, next - 0x60, go)) return 0;
        swap(r, 4, 1, go);
        swap(r + 4, 2, 6, go);
        swap(r + 0x10, 4, (mesh ? 0x50 : 0x30) / 4, go);
        ofs += next;
    } while (!last);
    if (seam != 0) {
        if (seam < ofs || (seam & 15) != 0 || !fits(seam, 0x10, size)) return 0;
        vtx = Le_32(p + seam);
        tri = Le_32(p + seam + 4);
        vtxOfs = Le_32(p + seam + 8);
        triOfs = Le_32(p + seam + 12);
        if (vtx > size / 0x70 || tri > size / 0x20 || vtxOfs < seam + 0x10 || !fits(vtxOfs, vtx * 0x70, size)
            || triOfs < vtxOfs + vtx * 0x70 || !fits(triOfs, tri * 0x20, size)) return 0;
        swap(p + seam, 4, 4, go);
        swap(p + vtxOfs, 4, vtx * 0x70 / 4, go);
        for (i = 0; i < tri; i++) {
            swap(p + triOfs + i * 0x20, 4, 4, go);
            swap(p + triOfs + i * 0x20 + 0x10, 8, 2, go); /* two TEX0 values */
        }
    }
    swap(p + 4, 4, 0x28 / 4, go);    /* up to alphaRow; then bytes until 0x58 */
    swap(p + 0x58, 4, 0x1C / 4, go);
    return 1;
}

typedef struct {
    uint32_t ofs, end;
} Region;

/* Notes a region to swap: 1 new, 0 already there, -1 it overlaps another one. */
static int claim(Region *r, uint32_t *n, uint32_t ofs, uint32_t len) {
    uint32_t i;
    for (i = 0; i < *n; i++) {
        if (r[i].ofs == ofs && r[i].end == ofs + len) return 0;
        if (ofs < r[i].end && r[i].ofs < ofs + len) return -1;
    }
    r[*n].ofs = ofs;
    r[(*n)++].end = ofs + len;
    return 1;
}

/* BobjAnim, a motion: header, events of 0x10 bytes, tracks and hit volumes. Nodes may share a track, and events a
   volume. */
#define NODES 71
#define EVENTS 0x94

static int conv_anim(uint8_t *p, uint32_t size, int go) {
    Region region[NODES + 255];
    uint32_t events, first, i, k, ofs, count, rotOnly, n = 0;
    uint8_t *t;
    int isNew;
    if (size < EVENTS) return 0;
    events = p[1];
    first = EVENTS + events * 0x10;
    if (first > size) return 0;
    for (i = 0; i < NODES; i++) {
        ofs = Le_16(p + 6 + i * 2) * 4u;
        for (k = 0; k < i && Le_16(p + 6 + k * 2) * 4u != ofs; k++) {}
        if (ofs == 0 || k < i) continue; /* no track, or swapped already */
        if (ofs < first || !fits(ofs, 4, size)) return 0;
        t = p + ofs;
        rotOnly = Le_16(t) & 1;
        count = Le_16(t + 2);
        k = 4 + count * (rotOnly ? 10 : 0x18);
        if (!fits(ofs, k, size) || claim(region, &n, ofs, k) != 1) return 0;
        swap(t, 2, 2, go);
        swap(t + 4, 4, count * (rotOnly ? 2 : 6), go);
        if (rotOnly) swap(t + 4 + count * 8, 2, count, go);
    }
    for (i = 0; i < events; i++) {
        t = p + EVENTS + i * 0x10;
        if (Le_32(t) & 1) { /* a hit window: it has a volume */
            ofs = Le_16(t + 0xA) * 4u;
            if (ofs < first || !fits(ofs, 0x1C, size)) return 0;
            isNew = claim(region, &n, ofs, 0x1C);
            if (isNew < 0) return 0;
            if (isNew) swap(p + ofs, 4, 7, go);
        }
        swap(t, 4, 2, go);
        swap(t + 8, 2, 2, go);
        swap(t + 0xC, 4, 1, go);
    }
    swap(p + 2, 2, 2 + NODES, go);
    return 1;
}

int Le_ConvertAnim(uint8_t *anim, uint32_t size) {
    return conv_anim(anim, size, 0) && conv_anim(anim, size, 1);
}

/* Entries 0x35..0xFC, BObjLipData ("LIPS"). */
static int conv_lips(uint8_t *p, uint32_t size, int go) {
    uint32_t count;
    if (size < 0x10 || memcmp(p, "LIPS", 4) != 0) return 0;
    count = Le_16(p + 8);
    if (!fits(0x10, count * 4, size)) return 0;
    swap(p + 0x10, 2, count * 2, go);
    swap(p + 8, 2, 1, go);
    return 1;
}

/* Entry n of a model file. */
static int conv_entry(uint32_t n, uint8_t *p, uint32_t size, int go) {
    /* 0x12 BtlParam and BtlTechBParam */
    static const Field param[] = {{0, 2, 1}, {4, 4, 21}, {0x5C, 4, 5}, {0x70, 2, 2}, {0x74, 4, 3}, {0x80, 2, 2}, {0xC8, 4, 1}};
    static const Field attack[] = {{0, 4, 1}, {4, 2, 7}};                                          /* 0x13 BtlAtkRecord */
    static const Field kiBlast[] = {{0, 2, 1}, {4, 4, 8}, {0x28, 4, 2}};                           /* 0x14 BtlKiBlastData */
    static const Field move[] = {{0, 4, 40}};                                                      /* 0x15 BtlMoveData */
    /* 0x17 BObjChainParam */
    static const Field chain[] = {{0x10, 4, 48}, {0xE0, 2, 16}, {0x110, 4, 32}, {0x1A0, 2, 16}, {0x1D0, 4, 32},
                                  {0x260, 4, 32}, {0x300, 4, 16}};
    /* 0x18 BtlSuperData (EftSuperSrc) */
    static const Field super[] = {{0, 4, 6}, {0x18, 2, 6}, {0x24, 4, 27}, {0xD4, 4, 24}, {0x16C, 4, 39}, {0x208, 2, 6},
                                  {0x214, 4, 3}, {0x22C, 4, 6}};
    static const Field skill[] = {{0, 4, 4}, {0x10, 2, 4}, {0x18, 4, 8}, {0x74, 4, 8}, {0xA0, 4, 10}}; /* 0x19 BtlSkillData */
    static const Field cut[] = {{4, 4, 7}, {0x20, 2, 2}};                                          /* 0x1C ChrCamCutDef */

    if (n == 2) return conv_body(p, size, go);
    if (n == 3) return conv_model(p, size, go);
    if (n >= 4 && n <= 0xB) return conv_chain(p, size, go);
    if (n == 0x12) return RECORDS(0xCC, 1, param);
    if (n == 0x13) return RECORDS(0x30, ~0u, attack);
    if (n == 0x14) return RECORDS(0x34, 13, kiBlast);
    if (n == 0x15) return RECORDS(0xA0, 1, move);
    if (n == 0x17) return RECORDS(0x355, 1, chain);
    if (n == 0x18) return RECORDS(0x244, 1, super);
    if (n == 0x19) return RECORDS(0xC8, 1, skill);
    if (n == 0x1C) return RECORDS(0x24, ~0u, cut);
    if (n >= 0x1D && n <= 0x24) return conv_anim(p, size, go);
    if (n >= 0x25 && n <= 0x2B) return Le_ConvertCamAnim(p, size, go);
    if (n >= 0x2C && n <= 0x34) { /* UTF-16 text, byte order mark first */
        if (size < 2 || Le_16(p) != 0xFEFF) return 0;
        swap(p, 2, size / 2, go);
        return 1;
    }
    if (n >= 0x35) return conv_lips(p, size, go);
    return 1; /* textures; 0x16 (talk table) and 0x1B (AI) are bytes */
}

/* A texture table is not one: its second word, an offset counted in words, is too small for that. */
static int pack_ok(const uint8_t *p, uint32_t size) {
    uint32_t count, i, ofs, prev;
    if (size < 12) return 0;
    count = Le_32(p);
    if (count == 0 || count > 0x1000 || !fits(0, (count + 2) * 4, size)) return 0;
    prev = (count + 2) * 4;
    for (i = 1; i <= count + 1; i++) {
        ofs = Le_32(p + i * 4);
        if (ofs < prev || ofs > size || (ofs & 15) != 0) return 0;
        prev = ofs;
    }
    return 1;
}

/* "V000", EftSprPack: header, layers, then the keys of every layer in order. */
static int conv_sprite(uint8_t *p, uint32_t size, int go) {
    static const Field layer[] = {{8, 2, 2}, {0x10, 4, 3}, {0x1C, 2, 2}};
    static const Field key[] = {{0, 4, 12}, {0x34, 4, 3}};
    uint32_t layers, ofs, keys = 0, i;
    if (size < 0x20 || memcmp(p, "V000", 4) != 0) return 0;
    layers = p[4];
    ofs = Le_32(p + 8);
    if (!fits(0x20, layers * 0x20, size) || ofs < 0x20 + layers * 0x20) return 0;
    for (i = 0; i < layers; i++) keys += p[0x20 + i * 0x20 + 4];
    if (!fits(ofs, keys * 0x40, size)) return 0;
    if (keys != 0) conv_records(p + ofs, keys * 0x40, 0x40, keys, key, 2, go);
    if (layers != 0) conv_records(p + 0x20, layers * 0x20, 0x20, layers, layer, 3, go);
    swap(p + 8, 4, 1, go);
    return 1;
}

enum {
    MODEL,    /* a model file */
    MOTIONS,  /* +8 */
    EFFECTS,  /* +9: 1..5 TECH, 6 FIGHTER */
    TECH,     /* a technique slot (obj->unk9C): 1 what it draws, 3 numbers, 4.. its effect set */
    FIGHTER,  /* the fighter's own effects (obj->unk58, BtlScene_GetCharPackEntry) */
    SET,      /* an effect set alone */
    SPRITE,   /* sprite animation and its textures */
    CAMERAS,
    PROPS     /* models, meshes and textures */
};

static int conv_pack(int kind, uint8_t *p, uint32_t size, int go);

/* What a technique or a ki blast draws: a mesh, a texture file, a model file, or a pack of them (a mesh and its
   texture, a model per costume). */
static int conv_prop(uint8_t *p, uint32_t size, int go) {
    if (size >= 0x10 && memcmp(p, "DBES", 4) == 0) { /* EftMeshData: words throughout */
        swap(p, 4, size / 4, go);
        return 1;
    }
    if (!pack_ok(p, size)) return 1;
    return conv_pack(Le_32(p) == MODEL_ENTRIES ? MODEL : PROPS, p, size, go);
}

static int conv_item(int kind, uint32_t n, uint8_t *p, uint32_t size, int go) {
    switch (kind) {
    case MODEL:
        return conv_entry(n, p, size, go);
    case EFFECTS:
        return n <= 6 && conv_pack(n == 6 ? FIGHTER : TECH, p, size, go);
    case TECH:
        if (n == 1) return conv_prop(p, size, go);
        if (n == 3) swap(p, 4, size / 4, go); /* vectors; no reader found */
        return n != 2;
    case FIGHTER:
        switch (n) {
        case 1: /* BtlScene_TestCharPackBit */
            swap(p, 4, size / 4, go);
            return 1;
        case 3: case 4: /* ki blasts: an effect set, or a model for those of types 2 and 3 */
            if (!pack_ok(p, size)) return 0;
            if (fits(Le_32(p + 4), 4, size) && Le_32(p + Le_32(p + 4)) == MODEL_ENTRIES) return conv_pack(PROPS, p, size, go);
            return conv_pack(SET, p, size, go);
        case 2: case 7: case 9: case 0xB:
            return conv_pack(SET, p, size, go);
        case 6:
            return conv_pack(SPRITE, p, size, go);
        case 8:
            return conv_pack(CAMERAS, p, size, go);
        }
        return 0;
    case SPRITE:
        return n != 1 || conv_sprite(p, size, go);
    case CAMERAS:
        return Le_ConvertCamAnim(p, size, go);
    case PROPS:
        return conv_prop(p, size, go);
    }
    return 1; /* MOTIONS; SET, done by Le_ConvertEftSet */
}

static int conv_pack(int kind, uint8_t *p, uint32_t size, int go) {
    uint32_t count, i, ofs, next;
    if (!pack_ok(p, size)) return 0;
    count = Le_32(p);
    if (kind == MODEL && count != MODEL_ENTRIES && count != 1) return 0; /* 1: a costume that does not exist */
    if ((kind == TECH || kind == SET) && !Le_ConvertEftSet(p, size, kind == TECH ? 4 : 1, go)) return 0;
    for (i = 1; i <= count; i++) {
        ofs = Le_32(p + i * 4);
        next = Le_32(p + i * 4 + 4);
        if (next != ofs && !conv_item(kind, i, p + ofs, next - ofs, go)) return 0;
    }
    swap(p, 4, count + 2, go);
    return 1;
}

int Le_ConvertChara(int id, uint8_t *file, uint32_t size) {
    int n = id >= 0xD1C ? 0 : (id - 0x590) % 10;
    int kind = n < 8 ? MODEL : n == 8 ? MOTIONS : EFFECTS;
    return conv_pack(kind, file, size, 0) && conv_pack(kind, file, size, 1);
}
