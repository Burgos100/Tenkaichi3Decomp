#include <string.h>
#include "le.h"

/*
 * Files 2 and 3 (common battle data), 6 and 7 (HUD), 8-0x149 (portraits of the HUD's team panel) and 0x1FF-0x2F8
 * (story battles). All but the portraits and the scripts are packs: word 0 = count, words 1..count = byte offset of
 * each entry, then the end offset, then zeros up to entry 1.
 *
 * Texture entries stay as they are: Res_RelocateOffsets (sys/gfxm_b_b.c) swaps their headers when they are bound.
 * Every converter runs its walk twice, with apply = 0 to check the whole file and then with apply = 1, so that a file
 * that is rejected has not been touched.
 */

/* The layout of a record is a list of {width, count} runs ended by 0; width 1 = bytes, which stay. */
static const uint8_t sWords[] = { 4, 1, 0 };
static const uint8_t sHalves[] = { 2, 1, 0 };

/* n records at p, of which len bytes are left in the entry. 0 when they do not fit. */
static int Fields(uint8_t *p, uint32_t len, uint32_t n, const uint8_t *run, int apply) {
    uint32_t stride = 0, i;
    const uint8_t *r;
    for (r = run; r[0] != 0; r += 2) stride += r[0] * r[1];
    if (n > len / stride) return 0;
    if (!apply) return 1;
    for (i = 0; i < n; i++) {
        for (r = run; r[0] != 0; r += 2) {
            Le_Swap(p, r[0], r[1]);
            p += r[0] * r[1];
        }
    }
    return 1;
}

static int Pack_Check(const uint8_t *file, uint32_t size) {
    uint32_t count, i, prev;
    if (size < 8) return 0;
    count = Le_32(file);
    if (count == 0 || count > size / 4 - 1) return 0;
    prev = (count + 1) * 4;
    for (i = 1; i <= count; i++) {
        uint32_t ofs = Le_32(file + i * 4);
        if (ofs < prev || ofs > size || ofs % 4 != 0) return 0;
        prev = ofs;
    }
    return 1;
}

/* Entry i (1..count) of a pack whose table is still little-endian. NULL past the end. */
static uint8_t *Pack_Entry(uint8_t *file, uint32_t size, uint32_t i, uint32_t *len) {
    uint32_t count = Le_32(file), ofs;
    if (i == 0 || i > count) return NULL;
    ofs = Le_32(file + i * 4);
    *len = (i < count ? Le_32(file + (i + 1) * 4) : size) - ofs;
    return file + ofs;
}

/* Last step of a pack: count, offsets and end offset. */
static void Pack_SwapTable(uint8_t *file) {
    Le_Swap(file, 4, Le_32(file + 4) / 4);
}

int Le_ConvertFighter(int id, uint8_t *file, uint32_t size) {
    /* One texture per character and side (BattleMember.buf), not parameters: those are in file 2 and in the model
       files. Only the shape is checked. */
    uint32_t entOfs;
    (void)id;
    if (size < 0x60) return 0;
    entOfs = Le_32(file + 4);
    return Le_32(file) == 1 && entOfs >= 2 && entOfs <= (size - 0x40) / 4;
}

/* ---- effect sets -------------------------------------------------------------------------------------------- */

static const uint8_t sSetHead[] = { 4, 1, 1, 4, 4, 6, 1, 8, 4, 6, 0 }; /* EftSetHead */
static const uint8_t sSetPart[] = { 1, 12, 4, 10, 1, 12, 0 };          /* EftSetDef / EftEmitDef */

/* First data entry of an emitter by group kind (EftSetPair.a); the second one is all floats. Kind 12
   (EftZapDef) is left out: no file of the disc has it. */
static const struct {
    uint8_t kind, count;
    uint8_t run[20];
} sEftPart[] = {
    { 2, 10, { 4, 3, 1, 4, 4, 3, 1, 4, 4, 3, 1, 4, 4, 16, 2, 1, 1, 6, 0 } }, /* EftRaysRayDef; the tail is below */
    { 5, 1, { 4, 1, 1, 12, 4, 3, 2, 6, 4, 182, 0 } },                       /* EftUPtclDef */
    { 9, 1, { 4, 142, 1, 12, 0 } },                                         /* EftQuadDef */
    { 10, 1, { 4, 126, 1, 4, 4, 4, 1, 4, 0 } },                             /* EftPart10Def */
    { 15, 1, { 4, 103, 1, 4, 4, 1, 0 } },                                   /* EftLinkDef */
    { 16, 1, { 4, 1, 1, 4, 4, 46, 0 } },                                    /* EftBillDef */
    { 17, 1, { 4, 1, 1, 4, 4, 22, 0 } },                                    /* EftRbnPrm */
    { 18, 1, { 4, 1, 1, 8, 4, 119, 0 } },                                   /* EftArcParam */
};

static int Eft_Part(uint32_t kind, uint8_t *p, uint32_t len, int apply) {
    uint32_t i;
    for (i = 0; i < sizeof(sEftPart) / sizeof(sEftPart[0]); i++) {
        if (sEftPart[i].kind != kind) continue;
        if (kind == 2) { /* EftRaysDef: count and flags after the ten rays */
            if (len < 0x4B8) return 0;
            Fields(p + 0x4B0, 8, 2, sWords, apply);
        }
        return Fields(p, len, sEftPart[i].count, sEftPart[i].run, apply);
    }
    return 0;
}

/* Kind 14: "V000" sprite animation (EftSprPack): head, layers, then every layer's keys one after the other. */
static int Eft_SprPack(uint8_t *p, uint32_t len, int apply) {
    static const uint8_t head[] = { 4, 1, 1, 4, 4, 1, 1, 20, 0 };
    static const uint8_t layer[] = { 1, 8, 2, 2, 1, 4, 4, 3, 2, 2, 0 };
    static const uint8_t key[] = { 4, 12, 1, 4, 4, 3, 0 };
    uint32_t layers, keys = 0, keysOfs, i;
    if (len < 0x20 || memcmp(p, "V000", 4) != 0) return 0;
    layers = p[4];
    keysOfs = Le_32(p + 8);
    if (0x20 + layers * 0x20 > len || keysOfs < 0x20 + layers * 0x20 || keysOfs > len || keysOfs % 4 != 0) return 0;
    for (i = 0; i < layers; i++) keys += p[0x20 + i * 0x20 + 4];
    return Fields(p + keysOfs, len - keysOfs, keys, key, apply) && Fields(p + 0x20, len - 0x20, layers, layer, apply) &&
           Fields(p, len, 1, head, apply);
}

int Le_ConvertEftSet(uint8_t *pack, uint32_t size, uint32_t idx, int apply) {
    uint32_t len, groups, parts = 0, next = idx + 1, g, j;
    uint8_t *head = Pack_Entry(pack, size, idx, &len), *p;
    if (head == NULL || len < 0x40) return 0;
    groups = head[4];
    if (0x40 + groups * 0x20 > len) return 0;
    for (g = 0; g < groups; g++) {
        const uint8_t *def = head + 0x40 + g * 0x20;
        uint32_t kind = def[0], n = def[1];
        parts += n;
        if (kind == 0) continue;
        next += def[2]; /* textures */
        for (j = 0; j < n; j++) {
            uint32_t l;
            p = Pack_Entry(pack, size, next++, &l);
            if (p == NULL || !(kind == 14 ? Eft_SprPack(p, l, apply) : Eft_Part(kind, p, l, apply))) return 0;
            if (kind == 2 || kind == 14) continue;
            p = Pack_Entry(pack, size, next++, &l);
            if (p == NULL || !Fields(p, l, l / 4, sWords, apply)) return 0;
        }
    }
    return Fields(head + 0x40 + groups * 0x20, len - 0x40 - groups * 0x20, parts, sSetPart, apply) &&
           Fields(head, len, 1, sSetHead, apply);
}

/* File 3 (gCommonRes->data[1]): the effects' common pack. */
static int Common_Effects(uint8_t *file, uint32_t size, int apply) {
    /* the ids given to EftEmit_LoadSet with common = 1: eft_r.c, eft_v_b.c, eft_ab_b.c, eft_o_c.c */
    static const uint16_t set[] = { 0xC, 0x20, 0x25, 0x4C, 0x66, 0x73, 0x88, 0x91, 0xA4, 0xB9, 0xF2, 0x11A,
                                    0x137, 0x158, 0x192, 0x1AA, 0x1C0, 0x1C1, 0x1CB, 0x1E6, 0x1FC, 0x217, 0x23F, 0x268 };
    /* aura, lightning, glow, the two disc meshes, flat colours, the energy ball's tail */
    static const uint16_t words[] = { 1, 4, 7, 0x239, 0x23B, 0x23D, 0x23E, 0x24E, 0x25A,
                                      0x261, 0x262, 0x263, 0x264, 0x265, 0x266, 0x267 };
    static const uint16_t ptcl[] = { 0x25D, 0x25F, 0x260 };
    static const uint8_t streak[] = { 4, 18, 1, 8, 0 };   /* EftStreakDef */
    static const uint8_t orbTail[] = { 4, 29, 1, 8, 0 };  /* EftOrbTailParam */
    uint32_t i, len;
    uint8_t *p;
    if (Le_32(file) != 0x27D) return 0;
    for (i = 0; i < sizeof(set) / sizeof(set[0]); i++) {
        if (!Le_ConvertEftSet(file, size, set[i], apply)) return 0;
    }
    for (i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        p = Pack_Entry(file, size, words[i], &len);
        if (!Fields(p, len, len / 4, sWords, apply)) return 0;
    }
    for (i = 0; i < sizeof(ptcl) / sizeof(ptcl[0]); i++) {
        p = Pack_Entry(file, size, ptcl[i], &len);
        if (!Eft_Part(5, p, len, apply)) return 0;
    }
    for (i = 0x24F; i <= 0x258; i++) {
        p = Pack_Entry(file, size, i, &len);
        if (!Fields(p, len, 1, streak, apply)) return 0;
    }
    p = Pack_Entry(file, size, 0x25B, &len);
    return Fields(p, len, 1, orbTail, apply);
}

/* ---- file 2 (gCommonRes->data[0]) --------------------------------------------------------------------------- */

/* The CPU player's data (AiThData): 41 section sizes, the action table, 8 rule lists and 32 profiles (bytes). */
static int Common_Ai(uint8_t *p, uint32_t len, int apply) {
    static const uint8_t rule[] = { 2, 1, 1, 26, 0 };
    static const uint8_t step[] = { 1, 4, 2, 2, 4, 3, 0 }; /* BtlAiSeqStep */
    uint32_t sect[41], ofs = 0x148, i;
    if (len < ofs) return 0;
    for (i = 0; i < 41; i++) {
        sect[i] = Le_32(p + i * 4);
        if (sect[i] > len - ofs || sect[i] % 4 != 0) return 0;
        ofs += sect[i];
    }
    if (sect[0] < 0x788) return 0;
    ofs = 0x148;
    Fields(p + ofs, 4, 2, sHalves, apply);                  /* number of actions and of steps (unread) */
    Fields(p + ofs + 8, 0x100, 0x80, sHalves, apply);       /* first step by action */
    Fields(p + ofs + 0x288, 0x100, 0x80, sHalves, apply);   /* flags by action */
    Fields(p + ofs + 0x788, sect[0] - 0x788, (sect[0] - 0x788) / 20, step, apply);
    ofs += sect[0];
    for (i = 1; i <= 8; i++) {
        uint32_t count = sect[i] < 8 ? 0xFFFF : Le_16(p + ofs);
        if (count > 0x7FFF || !Fields(p + ofs + 8, sect[i] - 8, count, rule, apply)) return 0;
        Fields(p + ofs, 2, 1, sHalves, apply);
        ofs += sect[i];
    }
    return Fields(p, len, 41, sWords, apply);
}

/* "CMAn" camera animation (DemoCamAnim): every number is a word; the magic is not read. */
int Le_ConvertCamAnim(uint8_t *p, uint32_t len, int apply) {
    uint32_t chan, count, pose, end, i;
    if (len < 0x24 || memcmp(p, "CMAn", 4) != 0) return 0;
    chan = Le_32(p + 8);
    count = Le_32(p + 0xC);
    pose = Le_32(p + 0x18);
    if (chan < 0x24 || chan > len || count > (len - chan) / 0x10 || pose < 0x24 || pose > len || len - pose < 0x20) return 0;
    end = chan + count * 0x10; /* the pose, the channels, then the keys in order: nothing overlaps */
    if (chan < pose + 0x20) return 0;
    for (i = 0; i < count; i++) {
        uint8_t *c = p + chan + i * 0x10;
        uint32_t keys = Le_32(c + 4), n = Le_32(c + 8);
        if (keys < end || keys > len || n > (len - keys) / 0x20 || !Fields(p + keys, n * 0x20, n * 8, sWords, apply)) return 0;
        end = keys + n * 0x20;
        Fields(c, 0x10, 4, sWords, apply);
    }
    Fields(p + pose, 0x20, 8, sWords, apply);
    return Fields(p + 4, 0x20, 8, sWords, apply);
}

/* "LIPS" track (BObjLipData): the key count, then {frame, mouth shape} pairs. */
static int Lips(uint8_t *p, uint32_t len, int apply) {
    uint32_t count;
    if (len == 0) return 1;
    if (len < 0x10 || memcmp(p, "LIPS", 4) != 0) return 0;
    count = Le_16(p + 8);
    return Fields(p + 0x10, len - 0x10, count * 2, sHalves, apply) && Fields(p + 8, 2, 1, sHalves, apply);
}

static int Common_Params(uint8_t *file, uint32_t size, int apply) {
    static const uint8_t cut[] = { 1, 4, 4, 7, 2, 2, 0 };                    /* ChrCamCutDef */
    static const uint8_t voice[] = { 2, 2, 4, 1, 0 };                       /* BtlVoiceEntry */
    static const uint8_t attack[] = { 1, 6, 2, 1, 4, 1, 1, 8, 2, 1, 1, 2, 0 }; /* BtlActAttackRec */
    uint32_t i, len;
    uint8_t *p;
    if (Le_32(file) != 0xD5) return 0;
    for (i = 1; i <= 0xD5; i++) {
        int ok = 1;
        p = Pack_Entry(file, size, i, &len);
        switch (i) {
        case 1: case 2: case 9: case 0xA: case 0xB: /* the light's texture, empty, prompt rows (bytes), empty */
            break;
        case 3:   /* flags by animation id */
        case 8:   /* health, ki and blast stocks by character */
        case 0xD: /* reference pose */
            ok = Fields(p, len, len / 4, sWords, apply);
            break;
        case 4: ok = Common_Ai(p, len, apply); break;
        case 5: ok = Fields(p, len, len / 36, cut, apply); break;
        case 6: ok = Fields(p, len, len / 8, voice, apply); break;
        case 7: ok = Fields(p, len, len / 24, attack, apply); break;
        case 0xC: ok = Le_ConvertCamAnim(p, len, apply); break;
        default: ok = Lips(p, len, apply); break;
        }
        if (!ok) return 0;
    }
    return 1;
}

/* ---- HUD and story ------------------------------------------------------------------------------------------ */

/* UTF-16 strings from entry first to the end of the pack. */
static int Texts(uint8_t *file, uint32_t size, uint32_t first, int apply) {
    uint32_t count = Le_32(file), i, len, ofs;
    if (first > count) return 0;
    for (i = first; i <= count; i++) {
        const uint8_t *p = Pack_Entry(file, size, i, &len);
        if (len < 4 || p[0] != 0xFF || p[1] != 0xFE) return 0;
    }
    ofs = Le_32(file + first * 4);
    return Fields(file + ofs, size - ofs, (size - ofs) / 2, sHalves, apply);
}

static int LipPack(uint8_t *file, uint32_t size, int apply) {
    uint32_t i, len;
    for (i = 1; i <= Le_32(file); i++) {
        uint8_t *p = Pack_Entry(file, size, i, &len);
        /* what follows the last track is the sector's padding */
        if (len >= 4 && Le_32(p) == 0) continue;
        if (!Lips(p, len, apply)) return 0;
    }
    return 1;
}

/* Chunk {tag, 0x10, data size, argument}, data, "EOFC" trailer; returns where the next one starts, 0 if it is not so. */
static uint32_t Script_Chunk(const uint8_t *file, uint32_t end, uint32_t ofs, const char *tag) {
    uint32_t len;
    if (end - ofs < 0x20 || memcmp(file + ofs, tag, 4) != 0 || Le_32(file + ofs + 4) != 0x10) return 0;
    len = Le_32(file + ofs + 8);
    if (len > end - ofs - 0x20 || len % 4 != 0 || memcmp(file + ofs + 0x10 + len, "EOFC", 4) != 0) return 0;
    return ofs + 0x20 + len;
}

/* GSC script (sys/gsc.h). Everything the engine reads is a word: chunk headers, command words and operand values.
   The bytes and the half inside a command word are reached through GSC_BYTE and GSC_HALF. String operands would end
   up scrambled, but no command reads one (Gsc_GetString has no callers). */
static int Script(uint8_t *file, uint32_t size) {
    uint32_t end = Script_Chunk(file, size, 0, "GSCF"), code, data, ofs;
    if (end == 0) return 0;
    code = Script_Chunk(file, end - 0x10, 0x10, "GSHD");
    data = code != 0 ? Script_Chunk(file, end - 0x10, code, "GSCD") : 0;
    if (data == 0 || Script_Chunk(file, end - 0x10, data, "GSDT") == 0) return 0;
    for (ofs = code + 0x10; ofs < data - 0x10;) {
        uint32_t next = Script_Chunk(file, data - 0x10, ofs, "GSAC");
        /* the interpreter stops at a word of kind 0 */
        if (next == 0 || next - ofs < 0x24 || (Le_32(file + next - 0x14) & 0xF) != 0) return 0;
        ofs = next;
    }
    Le_Swap(file, 4, end / 4);
    return 1;
}

static int Battle_Pack(int id, uint8_t *file, uint32_t size, int apply) {
    if (id == 2) return Common_Params(file, size, apply);
    if (id == 3) return Common_Effects(file, size, apply);
    if (id == 6 || id == 7) return Texts(file, size, 8, apply); /* entries 1 to 7: sprite sheets */
    if (id < 0x295) return Texts(file, size, 1, apply);
    return LipPack(file, size, apply);
}

int Le_ConvertBattle(int id, uint8_t *file, uint32_t size) {
    if (id >= 0x1FF && id < 0x231) return Script(file, size);
    if (!Pack_Check(file, size) || !Battle_Pack(id, file, size, 0)) return 0;
    Battle_Pack(id, file, size, 1);
    Pack_SwapTable(file);
    return 1;
}
