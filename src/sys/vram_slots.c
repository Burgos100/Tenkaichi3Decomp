#include "common.h"
#include "sys/vram_slots.h"

/* Persistent GS blocks for the menus' static textures (see sys/vram_slots.h).
 *
 * The three free stretches of GS memory left by the menus' framebuffers and scratch area. All bounds are GS
 * blocks (256 bytes) and page-aligned (32 blocks): the renderer's upload cache tracks 8 KB pages, so two
 * textures that share a page would invalidate each other every frame. The top eight pages of the last
 * stretch hold the palettes: palettes are tiny and may share pages with each other (a re-uploaded palette
 * only costs 1 KB), but they must never share one with a pixel slot.
 *
 * The title menu's textures need exactly the 148 pages these stretches hold (8 background tiles of 4 pages
 * and 15 Flash textures), so the allocator uses best fit and leaves the last eight pages of the top stretch
 * for the palettes. Textures that do not fit fall back to the old scratch block in the caller. */
#define PAGE_BLOCKS 32

typedef struct VramRegion {
    s32 start;
    s32 end; /* exclusive */
} VramRegion;

static VramRegion sFree[] = {
    { 0x2A00, 0x3000 }, /* between the depth buffer and the menus' scratch */
    { 0x3280, 0x3400 }, /* between the scratch and the battle's blocks */
    { 0x3400, 0x3F00 }, /* above the battle's blocks; the palette pool takes the top eight pages */
};
#define FREE_COUNT ((int)(sizeof(sFree) / sizeof(sFree[0])))

#define PALETTE_BASE 0x3F00
#define PALETTE_STRIDE 5
#define PALETTE_MAX 51 /* (0x4000 - 0x3F00) / 5 */

typedef struct VramSlot {
    s32 kind;
    u32 owner;
    s32 index;
    s32 block;
    s32 blocks; /* the page-aligned footprint the slot was given */
} VramSlot;

#define SLOT_MAX 160
static VramSlot sSlots[SLOT_MAX];
static int sSlotCount;
static VramSlot sPalettes[PALETTE_MAX];
static int sPaletteCount;

/* The slot for (kind, owner, index), or NULL. */
static VramSlot *slot_find(VramSlot *table, int count, s32 kind, u32 owner, s32 index) {
    int i;

    for (i = 0; i < count; i++) {
        if (table[i].kind == kind && table[i].owner == owner && table[i].index == index) {
            return &table[i];
        }
    }
    return NULL;
}

/* Takes `blocks` (a multiple of a page) from the smallest free stretch that holds it. */
static s32 region_take(s32 blocks) {
    int best = -1;
    int i;

    for (i = 0; i < FREE_COUNT; i++) {
        s32 size = sFree[i].end - sFree[i].start;
        if (size >= blocks && (best < 0 || size < sFree[best].end - sFree[best].start)) {
            best = i;
        }
    }
    if (best < 0) {
        return -1;
    }
    {
        s32 at = sFree[best].start;
        sFree[best].start += blocks;
        return at;
    }
}

s32 VramSlot_Pixels(s32 kind, u32 owner, s32 index, s32 blocks) {
    VramSlot *slot;
    s32 at;

    if (blocks <= 0) {
        return -1;
    }
    blocks = (blocks + PAGE_BLOCKS - 1) & ~(PAGE_BLOCKS - 1);
    slot = slot_find(sSlots, sSlotCount, kind, owner, index);
    if (slot != NULL && slot->blocks >= blocks) {
        return slot->block;
    }
    /* A different texture now lives at the same address and needs more room (a pack was freed and another
       allocated over it). Allocate a fresh slot rather than letting the larger upload overwrite the next one. */
    if (sSlotCount >= SLOT_MAX && slot == NULL) {
        return -1;
    }
    at = region_take(blocks);
    if (at < 0) {
        return -1;
    }
    if (slot == NULL) {
        slot = &sSlots[sSlotCount++];
        slot->kind = kind;
        slot->owner = owner;
        slot->index = index;
    }
    slot->block = at;
    slot->blocks = blocks;
    return at;
}

s32 VramSlot_Palette(s32 kind, u32 owner, s32 index) {
    VramSlot *slot;

    slot = slot_find(sPalettes, sPaletteCount, kind, owner, index);
    if (slot != NULL) {
        return slot->block;
    }
    if (sPaletteCount >= PALETTE_MAX) {
        return -1;
    }
    slot = &sPalettes[sPaletteCount];
    slot->kind = kind;
    slot->owner = owner;
    slot->index = index;
    slot->block = PALETTE_BASE + sPaletteCount * PALETTE_STRIDE;
    sPaletteCount++;
    return slot->block;
}
