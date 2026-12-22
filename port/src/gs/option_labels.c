/* The port's option rows, picker captions and "Back" label, made from the game's own label sheets.
 *
 * The Options movie's text clips use fixed pictures: rows are images 3 (off) and 7 (on), both out of the same
 * section-16 texture file; the picker's captions are images 11 and 14 of section 14; the bottom bar's text is
 * images 8 and 9 of section 27.  The game gives each of those pictures a 256-colour table and an 8-bit sheet,
 * and the clips pick a texture rectangle out of it.  This file keeps the original entries, adds generated
 * sheets beside them, and points the movie's texture bases at the enlarged entry tables:
 *
 *   rows:    tex[3] -> row shadow + 0        tex[7] -> row shadow + 2
 *            normal sheet at 4 + 3g, selected at 6 + 3g (both clips use 4 + 3g)
 *   values:  tex[11] -> value shadow + 0     tex[14] -> value shadow + 2
 *            normal sheet at 4 + 3g, selected at 6 + 3g
 *   bottom:  tex[8] -> bottom shadow + 0     tex[9] -> bottom shadow + 1
 *            normal sheet at 2 + 2g, selected at 3 + 2g
 *
 * The row sheets are 512 x 256 (eight 512 x 32 rows).  The value and bottom sheets keep their original 256-wide
 * format, so the centred 256-pixel crop of a composed 512 x 32 picture is written into them; the movie's own
 * 0..0x100 texture rectangles then show it without a change.  A generated sheet is a copy of the donor's upload
 * packet (header and pixel data), with the pixel bytes replaced through the same GS swizzle the game uses. */
/* PS3 only: it reads the game's structures, whose layout the PC's ordinary C files do not share. Elsewhere the
   Options screen keeps the game's own labels. */
#if defined(PORT_PS3)
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "option_labels.h"
#include "menu_font.h"
#include "menu_labels.h"
#include "../menu_json.h"
#include "../../../include/sys/gfxm_b_b.h"
/* menu_a.h declares Res_RelocateOffsets with void pointers; gfxm_b_b.h has the real types (menu_x.h renames a
   conflicting Snd_PlaySe the same way). */
#define Res_RelocateOffsets Res_RelocateOffsets_menuA
#include "../../../include/menu/menu_x.h"
#undef Res_RelocateOffsets
#include "../../../include/sys/heap.h"
#include "../port_addr.h"

_Static_assert(sizeof(TexEntry) == 0x40, "the layout of the game files");

/* The game's headers declare these with the PS2's own widths; the C library's <string.h> would disagree. */
extern void *memcpy(void *dst, const void *src, u32 n);
extern void *memset(void *dst, s32 c, u32 n);
extern s32 strcmp(const char *a, const char *b);

extern const char *Port_FileRoot(void); /* port/src/plat_file.c */


#define OL_MAX_TEXTS 96
#define OL_MAX_TEXT 32
#define OL_SHEET_ROWS 8
#define OL_PIC_W 512 /* the width of a composed picture (namefont.c's SHEET_W) */

#define OL_GROUPS 4
#define OL_ROW_SHADOW 16 /* 0..3 original, then 4 + 3g (g = 0..3) and 6 + 3g */
#define OL_VAL_SHADOW 16
#define OL_BOT_SHADOW 8

static int sBuilt;
static int sTextCount;
static char sText[OL_MAX_TEXTS][OL_MAX_TEXT];
static int sIsRow[OL_MAX_TEXTS];
static int sIsValue[OL_MAX_TEXTS];
static int sIsBack[OL_MAX_TEXTS];
static int sRowSlot[OL_MAX_TEXTS];
static int sValueSlot[OL_MAX_TEXTS];
static int sMade[OL_MAX_TEXTS];
static TexEntry *sRowShadow;
static TexEntry *sValShadow;
static TexEntry *sBotShadow;
static void *sRowPacket[OL_GROUPS][2];
static void *sValPacket[OL_GROUPS][2];
static void *sBotPacket[2];

static void ol_reset(void) {
    int i;
    for (i = 0; i < OL_MAX_TEXTS; i++) {
        sText[i][0] = '\0';
        sIsRow[i] = sIsValue[i] = sIsBack[i] = 0;
        sRowSlot[i] = sValueSlot[i] = -1;
        sMade[i] = 0;
    }
    sTextCount = 0;
}

static int ol_add(const char *text, int row, int value, int back) {
    int i;
    if (text == NULL || text[0] == '\0') {
        return -1;
    }
    for (i = 0; i < sTextCount; i++) {
        if (strcmp(sText[i], text) == 0) {
            sIsRow[i] |= row;
            sIsValue[i] |= value;
            sIsBack[i] |= back;
            return i;
        }
    }
    if (sTextCount >= OL_MAX_TEXTS) {
        fprintf(stderr, "bt3: options: too many different labels (max %d)\n", OL_MAX_TEXTS);
        return -1;
    }
    snprintf(sText[sTextCount], sizeof(sText[sTextCount]), "%s", text);
    sIsRow[sTextCount] = row;
    sIsValue[sTextCount] = value;
    sIsBack[sTextCount] = back;
    sRowSlot[sTextCount] = -1;
    sValueSlot[sTextCount] = -1;
    sMade[sTextCount] = 0;
    return sTextCount++;
}

/* The GS memory position of pixel (x, y) in an 8-bit sheet `width` pixels wide.  The game's write of the main
   menu's labels (src/menu/menu_a.c) and the port's name sheets (port/src/gs/namefont.c) use the same layout. */
static int ol_pixel_at(int x, int y, int width) {
    int block = (y & ~0xF) * width + (x & ~0xF) * 2;
    int swap = (((y + 2) >> 2) & 1) * 4;
    int line = (((y & ~3) >> 1) + (y & 1)) & 7;

    return block + line * width * 2 + ((x + swap) & 7) * 4 + ((y >> 1) & 1) + ((x >> 2) & 2);
}

static const unsigned char *ol_table(const TexEntry *e) {
    return e->clut != 0 ? (const unsigned char *)(uintptr_t)e->clut + 0x60 : NULL;
}

/* Copies the donor's whole upload packet into memory the game can reach.  The header describes the sheet, so the
   copy has the same size, format and palette; only the pixel bytes at +0x60 are replaced later. */
static void *ol_clone(TexEntry *e) {
    void *packet;
    const void *src;

    if (e->pix == 0 || e->pixSize <= 0) {
        return NULL;
    }
    packet = Heap_Alloc(e->pixSize, 0x20, 0, 2);
    if (packet == NULL) {
        return NULL;
    }
    src = (const void *)(uintptr_t)e->pix;
    memcpy(packet, src, (size_t)e->pixSize);
    e->pix = (u32)(uintptr_t)packet;
    return packet;
}

/* Writes one 512 x 32 picture into row `row` of a generated sheet.  `width` 512 keeps the whole picture; 256
   writes the centred 256-pixel crop. */
static void ol_write(void *packet, int width, int row, const unsigned char *pic, const unsigned char *table) {
    static unsigned char index[512 * 32];
    unsigned char *px;
    int x, y;
    int shift = 0;
    int clear = 0;

    if (packet == NULL || pic == NULL || table == NULL) {
        return;
    }
    MenuLabels_ItemPixels(pic, table, index);
    if (width != 512) {
        /* The 512-wide picture is composed from the left margin (start 8); the value and bottom clips show a
           256-wide window of the sheet.  Centre the picture's content on the canvas first, so that the centre
           256 pixels the clip reads hold it centred in the plate, as the donor pictures are. */
        int x0 = OL_PIC_W, x1 = -1, k;

        for (y = 0; y < 32; y++) {
            for (x = 0; x < OL_PIC_W; x++) {
                if (pic[(y * OL_PIC_W + x) * 4 + 3] != 0) {
                    if (x < x0) {
                        x0 = x;
                    }
                    if (x > x1) {
                        x1 = x;
                    }
                }
            }
        }
        if (x1 >= x0) {
            shift = (x0 + x1) / 2 - OL_PIC_W / 2;
        }
        for (k = 0; k < 256; k++) { /* the palette entry the compositor uses for transparency (alpha 0) */
            if (table[k * 4 + 3] == 0) {
                clear = k;
                break;
            }
        }
    }
    px = (unsigned char *)packet + 0x60;
    for (y = 0; y < 32; y++) {
        int gy = row * 32 + y;
        for (x = 0; x < width; x++) {
            int sx = width == 512 ? x : 128 + x + shift;
            px[ol_pixel_at(x, gy, width)] = sx >= 0 && sx < OL_PIC_W ? index[y * OL_PIC_W + sx] : (unsigned char)clear;
        }
    }
}

static int ol_used(int slot) {
    return slot >= 0;
}

static int ol_build_rows(unsigned char **normal, unsigned char **selected) {
    TexEntry *base = (TexEntry *)Port_Ptr(Option_TexAddr(3));
    int g, i;

    if (base == NULL || base[0].pix == 0 || base[2].pix == 0) {
        return 0;
    }
    sRowShadow = (TexEntry *)Heap_Alloc(sizeof(TexEntry) * OL_ROW_SHADOW, 0x20, 0, 2);
    if (sRowShadow == NULL) {
        return 0;
    }
    memset(sRowShadow, 0, sizeof(TexEntry) * OL_ROW_SHADOW);
    memcpy(sRowShadow, base, sizeof(TexEntry) * 4);
    for (g = 0; g < OL_GROUPS; g++) {
        int any = 0;
        for (i = 0; i < sTextCount; i++) {
            if (sRowSlot[i] >= 0 && sRowSlot[i] / OL_SHEET_ROWS == g) {
                any = 1;
                break;
            }
        }
        if (!any) {
            continue;
        }
        sRowShadow[4 + 3 * g] = sRowShadow[0];
        sRowShadow[6 + 3 * g] = sRowShadow[2];
        sRowPacket[g][0] = ol_clone(&sRowShadow[4 + 3 * g]);
        sRowPacket[g][1] = ol_clone(&sRowShadow[6 + 3 * g]);
        if (sRowPacket[g][0] == NULL || sRowPacket[g][1] == NULL) {
            return 0;
        }
        for (i = 0; i < sTextCount; i++) {
            if (!sMade[i] || sRowSlot[i] < 0 || sRowSlot[i] / OL_SHEET_ROWS != g) {
                continue;
            }
            ol_write(sRowPacket[g][0], 512, sRowSlot[i] % OL_SHEET_ROWS, normal[i], ol_table(&sRowShadow[4 + 3 * g]));
            ol_write(sRowPacket[g][1], 512, sRowSlot[i] % OL_SHEET_ROWS, selected[i], ol_table(&sRowShadow[6 + 3 * g]));
        }
    }
    return 1;
}

static int ol_build_values(unsigned char **normal, unsigned char **selected) {
    TexEntry *base = (TexEntry *)Port_Ptr(Option_TexAddr(11));
    int g, i;

    if (base == NULL || base[0].pix == 0 || base[2].pix == 0) {
        return 0;
    }
    sValShadow = (TexEntry *)Heap_Alloc(sizeof(TexEntry) * OL_VAL_SHADOW, 0x20, 0, 2);
    if (sValShadow == NULL) {
        return 0;
    }
    memset(sValShadow, 0, sizeof(TexEntry) * OL_VAL_SHADOW);
    memcpy(sValShadow, base, sizeof(TexEntry) * 4);
    for (g = 0; g < OL_GROUPS; g++) {
        int any = 0;
        for (i = 0; i < sTextCount; i++) {
            if (sValueSlot[i] >= 0 && sValueSlot[i] / OL_SHEET_ROWS == g) {
                any = 1;
                break;
            }
        }
        if (!any) {
            continue;
        }
        sValShadow[4 + 3 * g] = sValShadow[0];
        sValShadow[6 + 3 * g] = sValShadow[2];
        sValPacket[g][0] = ol_clone(&sValShadow[4 + 3 * g]);
        sValPacket[g][1] = ol_clone(&sValShadow[6 + 3 * g]);
        if (sValPacket[g][0] == NULL || sValPacket[g][1] == NULL) {
            return 0;
        }
        for (i = 0; i < sTextCount; i++) {
            if (!sMade[i] || sValueSlot[i] < 0 || sValueSlot[i] / OL_SHEET_ROWS != g) {
                continue;
            }
            ol_write(sValPacket[g][0], 256, sValueSlot[i] % OL_SHEET_ROWS, normal[i], ol_table(&sValShadow[4 + 3 * g]));
            ol_write(sValPacket[g][1], 256, sValueSlot[i] % OL_SHEET_ROWS, selected[i], ol_table(&sValShadow[6 + 3 * g]));
        }
    }
    return 1;
}

static int ol_build_bottom(unsigned char **normal, unsigned char **selected) {
    TexEntry *base = (TexEntry *)Port_Ptr(Option_TexAddr(8));
    int i;

    if (base == NULL || base[0].pix == 0 || base[1].pix == 0) {
        return 0;
    }
    sBotShadow = (TexEntry *)Heap_Alloc(sizeof(TexEntry) * OL_BOT_SHADOW, 0x20, 0, 2);
    if (sBotShadow == NULL) {
        return 0;
    }
    memset(sBotShadow, 0, sizeof(TexEntry) * OL_BOT_SHADOW);
    memcpy(sBotShadow, base, sizeof(TexEntry) * 2);
    sBotShadow[2] = sBotShadow[0];
    sBotShadow[3] = sBotShadow[1];
    sBotPacket[0] = ol_clone(&sBotShadow[2]);
    sBotPacket[1] = ol_clone(&sBotShadow[3]);
    if (sBotPacket[0] == NULL || sBotPacket[1] == NULL) {
        return 0;
    }
    for (i = 0; i < sTextCount; i++) {
        if (sMade[i] && sIsBack[i]) {
            ol_write(sBotPacket[0], 256, 0, normal[i], ol_table(&sBotShadow[2]));
            ol_write(sBotPacket[1], 256, 0, selected[i], ol_table(&sBotShadow[3]));
            break;
        }
    }
    return 1;
}

/* Points the movie's texture bases at the shadow tables.  Done after every build, including one whose sheets were
   already made: a new Options screen loads the donor entries again.  These bases are host pointers held in the
   game's 4-byte tex[] slots, like MTEX's: the movie dereferences them directly, so they must not be window
   addresses (the entries' own pix/clut fields stay game addresses for the DMA). */
static void ol_apply(void) {
    Option_TexAddrSet(3, (u32)(uintptr_t)(void *)sRowShadow);
    Option_TexAddrSet(7, (u32)(uintptr_t)(void *)(sRowShadow + 2));
    Option_TexAddrSet(11, (u32)(uintptr_t)(void *)sValShadow);
    Option_TexAddrSet(14, (u32)(uintptr_t)(void *)(sValShadow + 2));
    Option_TexAddrSet(8, (u32)(uintptr_t)(void *)sBotShadow);
    Option_TexAddrSet(9, (u32)(uintptr_t)(void *)(sBotShadow + 1));
}

static void ol_free_packets(void) {
    int g;
    for (g = 0; g < OL_GROUPS; g++) {
        if (sRowPacket[g][0] != NULL) { Heap_Free(sRowPacket[g][0]); sRowPacket[g][0] = NULL; }
        if (sRowPacket[g][1] != NULL) { Heap_Free(sRowPacket[g][1]); sRowPacket[g][1] = NULL; }
        if (sValPacket[g][0] != NULL) { Heap_Free(sValPacket[g][0]); sValPacket[g][0] = NULL; }
        if (sValPacket[g][1] != NULL) { Heap_Free(sValPacket[g][1]); sValPacket[g][1] = NULL; }
    }
    if (sBotPacket[0] != NULL) { Heap_Free(sBotPacket[0]); sBotPacket[0] = NULL; }
    if (sBotPacket[1] != NULL) { Heap_Free(sBotPacket[1]); sBotPacket[1] = NULL; }
    if (sRowShadow != NULL) { Heap_Free(sRowShadow); sRowShadow = NULL; }
    if (sValShadow != NULL) { Heap_Free(sValShadow); sValShadow = NULL; }
    if (sBotShadow != NULL) { Heap_Free(sBotShadow); sBotShadow = NULL; }
}

int OptionLabels_Build(void) {
    MenuJsonTree *tree = MenuJson_Mutable();
    const char *texts[OL_MAX_TEXTS];
    unsigned char *normal[OL_MAX_TEXTS];
    unsigned char *selected[OL_MAX_TEXTS];
    int i, rowNext = 0, valueNext = 0;

    if (sBuilt) {
        if (Option_Alive()) {
            ol_apply();
        }
        return 1;
    }
    if (!Option_Alive() || tree == NULL || !tree->loaded) {
        return 0;
    }
    ol_reset();
    for (i = 0; i < tree->count; i++) {
        MenuJsonItem *it = &tree->item[i];
        it->label = ol_add(it->title, 1, 0, 0);
        if (it->valueCount > 0) {
            it->valueLabel[0] = ol_add(it->values[0].text, 0, 1, 0);
            it->valueLabel[1] = ol_add(it->values[1].text, 0, 1, 0);
        } else {
            it->valueLabel[0] = it->valueLabel[1] = -1;
        }
    }
    (void)ol_add("Back", 0, 0, 1);
    for (i = 0; i < sTextCount; i++) {
        if (sIsRow[i]) {
            if (rowNext >= OL_GROUPS * OL_SHEET_ROWS) {
                fprintf(stderr, "bt3: options: too many row labels (max %d)\n", OL_GROUPS * OL_SHEET_ROWS);
                return 0;
            }
            sRowSlot[i] = rowNext++;
        }
        if (sIsValue[i]) {
            if (valueNext >= OL_GROUPS * OL_SHEET_ROWS) {
                fprintf(stderr, "bt3: options: too many value labels (max %d)\n", OL_GROUPS * OL_SHEET_ROWS);
                return 0;
            }
            sValueSlot[i] = valueNext++;
        }
    }
    for (i = 0; i < sTextCount; i++) {
        texts[i] = sText[i];
        normal[i] = selected[i] = NULL;
    }
    if (!MenuFont_ComposeTexts(Port_FileRoot(), texts, sTextCount, normal, selected)) {
        /* The pre-cut font is part of the port's data. If it is absent (an old install), the disc's own letters
           are still cut here, which is slower but keeps the rows readable. */
        fprintf(stderr, "bt3: options: the menu font is unavailable; cutting the labels from the disc\n");
        if (!MenuLabels_ComposeTexts(Port_FileRoot(), texts, sTextCount, normal, selected)) {
            fprintf(stderr, "bt3: options: the option labels were not made; the game's own labels stay\n");
            return 0;
        }
    }
    for (i = 0; i < sTextCount; i++) {
        sMade[i] = normal[i] != NULL || selected[i] != NULL;
    }
    if (!ol_build_rows(normal, selected)) {
        goto fail;
    }
    if (!ol_build_values(normal, selected)) {
        goto fail;
    }
    if (!ol_build_bottom(normal, selected)) {
        goto fail;
    }
    for (i = 0; i < sTextCount; i++) {
        free(normal[i]);
        free(selected[i]);
    }
    sBuilt = 1;
    ol_apply();
    return 1;

fail:
    fprintf(stderr, "bt3: options: the generated label sheets could not be made; the game's own labels stay\n");
    ol_free_packets();
    for (i = 0; i < sTextCount; i++) {
        free(normal[i]);
        free(selected[i]);
    }
    return 0;
}

void OptionLabels_Term(void) {
    ol_free_packets();
    sBuilt = 0;
}

int OptionLabels_Row(int label, int *tex, int *row) {
    int slot;
    if (!sBuilt || tex == NULL || row == NULL || label < 0 || label >= sTextCount || !sMade[label]) {
        return 0;
    }
    slot = sRowSlot[label];
    if (slot < 0) {
        return 0;
    }
    *tex = 4 + 3 * (slot / OL_SHEET_ROWS);
    *row = slot % OL_SHEET_ROWS;
    return 1;
}

int OptionLabels_Value(int label, int *tex, int *row) {
    int slot;
    if (!sBuilt || tex == NULL || row == NULL || label < 0 || label >= sTextCount || !sMade[label]) {
        return 0;
    }
    slot = sValueSlot[label];
    if (slot < 0) {
        return 0;
    }
    *tex = 4 + 3 * (slot / OL_SHEET_ROWS);
    *row = slot % OL_SHEET_ROWS;
    return 1;
}

int OptionLabels_Back(int *tex, int *row) {
    int i;
    if (!sBuilt || tex == NULL || row == NULL) {
        return 0;
    }
    for (i = 0; i < sTextCount; i++) {
        if (sIsBack[i] && sMade[i]) {
            *tex = 2;
            *row = 0;
            return 1;
        }
    }
    return 0;
}
#else
#include "option_labels.h"

int OptionLabels_Build(void) { return 0; }
void OptionLabels_Term(void) {}
int OptionLabels_Row(int label, int *tex, int *row) { (void)label; (void)tex; (void)row; return 0; }
int OptionLabels_Value(int label, int *tex, int *row) { (void)label; (void)tex; (void)row; return 0; }
int OptionLabels_Back(int *tex, int *row) { (void)tex; (void)row; return 0; }
#endif
