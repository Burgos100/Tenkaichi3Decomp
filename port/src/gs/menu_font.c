/* Reads the pre-cut menu font (bt3_menu_font.bin) and composes labels from it.
 *
 * The file is little-endian and self-describing; its layout is written by port/tools/make_menu_font.c and is:
 *
 *   char     magic[8]   "BT3MFONT"
 *   u32      version    1
 *   u32      styles     (2)
 *   u32      reserved   0
 *   styles times:
 *     u32    id         0 normal, 1 selected
 *     u32    rowH       32
 *     u8     outline[3], u8 pad
 *     u8     ramp[64][4]                    (not needed to compose; kept for inspection)
 *     f32    space, margin, centre
 *     u32    glyphCount
 *     glyphCount times:
 *       u32 ch, i32 w, h, ox, oy, sw, sy0, sy1
 *       f32 lb, rb
 *       u32 offset, size   (RGBA pixels, offset from the file's start)
 *
 * The composition below is namefont.c's NameFont_Compose, unchanged: the same letter positions, the same 3-pixel
 * outline, the same shadow and the same PS2 alpha.  Only the letters now come from the file instead of from a
 * fresh cut of the disc's sheets at Options time. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "menu_font.h"

#define MF_SHEET_W 512
#define MF_GLYPHS 128
#define MF_OUTLINE_R 3.0f
#define MF_SHADOW_DX 4
#define MF_SHADOW_DY 3
#define MF_SHADOW_SIGMA 1.25f

typedef struct MfGlyph {
    int w, h, ox, oy, sw;
    float lb, rb;
    const uint8_t *px;
} MfGlyph;

typedef struct MfStyle {
    int rowH;
    uint8_t outline[3];
    float space, margin, centre;
    MfGlyph g[MF_GLYPHS];
} MfStyle;

static uint8_t *sFile;
static long sSize;
static MfStyle sStyle[2];
static int sHave[2];
static int sState; /* 0 untried, 1 ready, -1 not available */

extern uint8_t *Port_FileLoad(const char *path, long *size); /* plat_file.c */
extern const char *Port_FileRoot(void);

static uint32_t mf_u32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int32_t mf_i32(const uint8_t *p) {
    return (int32_t)mf_u32(p);
}

static float mf_f32(const uint8_t *p) {
    uint32_t u = mf_u32(p);
    float f;
    memcpy(&f, &u, 4);
    return f;
}

/* Reads and checks the whole file.  Offsets are checked against the file's length before any letter is used. */
static int mf_load(void) {
    char path[1200];
    long size = 0;
    size_t at;
    uint32_t styles, i;
    int s;

    if (sState != 0) {
        return sState > 0;
    }
    sState = -1;
    snprintf(path, sizeof(path), "%s/game-text/assets/bt3_menu_font.bin", Port_FileRoot());
    sFile = Port_FileLoad(path, &size);
    if (sFile == NULL || size < 20) {
        fprintf(stderr, "bt3: options: %s is missing or unreadable\n", path);
        return 0;
    }
    sSize = size;
    if (memcmp(sFile, "BT3MFONT", 8) != 0 || mf_u32(sFile + 8) != 1) {
        fprintf(stderr, "bt3: options: %s is not a version 1 menu font\n", path);
        return 0;
    }
    styles = mf_u32(sFile + 12);
    if (styles == 0 || styles > 2) {
        fprintf(stderr, "bt3: options: %s has %lu styles (expected 2)\n", path, (unsigned long)styles);
        return 0;
    }
    at = 20;
    for (s = 0; s < 2; s++) {
        sHave[s] = 0;
    }
    for (i = 0; i < styles; i++) {
        uint32_t id, n, k;
        int rowH;
        MfStyle *st;

        if (at + 8 + 4 + 256 + 12 + 4 > (size_t)size) {
            goto bad;
        }
        id = mf_u32(sFile + at);
        rowH = mf_i32(sFile + at + 4);
        if (id > 1 || rowH <= 0 || rowH > 64) {
            goto bad;
        }
        st = &sStyle[id];
        st->rowH = rowH;
        memcpy(st->outline, sFile + at + 8, 3);
        at += 8 + 4 + 256;
        st->space = mf_f32(sFile + at);
        st->margin = mf_f32(sFile + at + 4);
        st->centre = mf_f32(sFile + at + 8);
        at += 12;
        n = mf_u32(sFile + at);
        at += 4;
        if (n > MF_GLYPHS) {
            goto bad;
        }
        for (k = 0; k < n; k++) {
            uint32_t ch, off, bytes;
            MfGlyph *g;
            int w, h;

            if (at + 48 > (size_t)size) {
                goto bad;
            }
            ch = mf_u32(sFile + at);
            if (ch <= 32 || ch >= MF_GLYPHS) {
                goto bad;
            }
            w = mf_i32(sFile + at + 4);
            h = mf_i32(sFile + at + 8);
            off = mf_u32(sFile + at + 40);
            bytes = mf_u32(sFile + at + 44);
            if (w <= 0 || h <= 0 || w > 512 || h > 512 ||
                (uint32_t)w * (uint32_t)h * 4 > bytes || off > (uint32_t)size ||
                bytes > (uint32_t)size - off) {
                goto bad;
            }
            g = &st->g[ch];
            g->w = w;
            g->h = h;
            g->ox = mf_i32(sFile + at + 12);
            g->oy = mf_i32(sFile + at + 16);
            g->sw = mf_i32(sFile + at + 20);
            g->lb = mf_f32(sFile + at + 32);
            g->rb = mf_f32(sFile + at + 36);
            g->px = sFile + off;
            at += 48;
        }
        sHave[id] = 1;
    }
    if (!sHave[0] || !sHave[1]) {
        goto bad;
    }
    sState = 1;
    return 1;

bad:
    fprintf(stderr, "bt3: options: %s is damaged\n", path);
    return 0;
}

/* The pre-composed label pictures (bt3_menu_labels.bin, made by the same offline tool).  The shipped menu has a
   fixed set of titles, values and the Back bar; composing them at Options time cost seconds, so they sit beside
   the font as ready-made 512 x 32 pictures.  Lookup is by a hash of the text, so a menu JSON with new text simply
   falls back to composing the letters from the font. */
typedef struct MfLabel {
    uint32_t hash, w, h, no, ns, so, ss;
} MfLabel;

static uint8_t *sLabelFile;
static long sLabelSize;
static int sLabelState;
static MfLabel sLabel[64];
static int sLabelCount;

static uint32_t mf_hash(const char *s) {
    uint32_t h = 2166136261u;

    while (*s != '\0') {
        h ^= (unsigned char)*s++;
        h *= 16777619u;
    }
    return h;
}

static int mf_labels_load(void) {
    char path[1200];
    long size = 0;
    uint32_t version, count, i;

    if (sLabelState != 0) {
        return sLabelState > 0;
    }
    sLabelState = -1;
    snprintf(path, sizeof(path), "%s/game-text/assets/bt3_menu_labels.bin", Port_FileRoot());
    sLabelFile = Port_FileLoad(path, &size);
    if (sLabelFile == NULL || size < 16) {
        return 0;
    }
    sLabelSize = size;
    if (memcmp(sLabelFile, "BT3MLBL", 8) != 0 || mf_u32(sLabelFile + 8) != 1) {
        return 0;
    }
    count = mf_u32(sLabelFile + 12);
    if (count == 0 || count > 64 || 16 + (size_t)count * 28 > (size_t)size) {
        return 0;
    }
    for (i = 0; i < count; i++) {
        const uint8_t *p = sLabelFile + 16 + (size_t)i * 28;
        MfLabel e;

        e.hash = mf_u32(p + 0);
        e.w = mf_u32(p + 4);
        e.h = mf_u32(p + 8);
        e.no = mf_u32(p + 12);
        e.ns = mf_u32(p + 16);
        e.so = mf_u32(p + 20);
        e.ss = mf_u32(p + 24);
        if (e.w != MF_SHEET_W || e.h != 32 || e.ns == 0 || e.ss != e.ns ||
            (uint64_t)e.w * e.h * 4 != e.ns ||
            e.no > (uint32_t)size || e.ns > (uint32_t)size - e.no ||
            e.so > (uint32_t)size || e.ss > (uint32_t)size - e.so) {
            return 0;
        }
        sLabel[i] = e;
    }
    sLabelCount = (int)count;
    sLabelState = 1;
    return 1;
}

static const MfLabel *mf_label_find(const char *text) {
    uint32_t h = mf_hash(text);
    int i;

    for (i = 0; i < sLabelCount; i++) {
        if (sLabel[i].hash == h) {
            return &sLabel[i];
        }
    }
    return NULL;
}

int MenuFont_Ready(void) {
    return mf_load();
}

/* namefont.c's NameFont_Compose for a 32-pixel option row.  Straight RGBA, malloc'd. */
unsigned char *MenuFont_Compose(int style, const char *text, int *w, int *h) {
    const MfStyle *st;
    const unsigned char *c;
    float pen = 0.0f, width, start, *fill, *bodyA, *shadow, *tmp, kern[2 * 8 + 1];
    int W, H, n = 0, i, x, y, dx, dy, last = -1, pendingSpace = 0;
    uint8_t *rgb, *out;
    struct {
        int ch;
        float x;
    } item[128];

    if (!mf_load() || style < 0 || style > 1 || text == NULL) {
        return NULL;
    }
    st = &sStyle[style];
    for (c = (const unsigned char *)text; *c != '\0'; c++) {
        if (*c == ' ') {
            pendingSpace += last >= 0; /* (blanks in front of the label do not count) */
            continue;
        }
        if (*c >= MF_GLYPHS || st->g[*c].px == NULL || n == 128) {
            return NULL;
        }
        if (last >= 0) {
            pen += st->g[last].rb + st->g[*c].lb + (float)pendingSpace * st->space;
        }
        pendingSpace = 0;
        item[n].ch = *c;
        item[n].x = pen;
        n++;
        pen += (float)st->g[*c].sw;
        last = *c;
    }
    if (n == 0) {
        return NULL;
    }
    width = pen;
    H = st->rowH;
    W = MF_SHEET_W;
    start = st->margin;
    if (start + width > (float)W) {
        return NULL; /* the row's clips show exactly 512 pixels */
    }
    fill = (float *)calloc((size_t)W * H * 4, sizeof(float));
    rgb = (uint8_t *)calloc((size_t)W * H, 3);
    out = (uint8_t *)calloc((size_t)W * H, 4);
    if (fill == NULL || rgb == NULL || out == NULL) {
        free(fill);
        free(rgb);
        free(out);
        return NULL;
    }
    bodyA = fill + (size_t)W * H;
    shadow = bodyA + (size_t)W * H;
    tmp = shadow + (size_t)W * H;
    /* the fills, each letter at the height it has on the disc (the colour ramp runs down the row) */
    for (i = 0; i < n; i++) {
        const MfGlyph *g = &st->g[item[i].ch];
        int gx = (int)floorf(start + item[i].x + 0.5f) + g->ox;
        for (y = 0; y < g->h; y++) {
            for (x = 0; x < g->w; x++) {
                const uint8_t *p = g->px + (y * g->w + x) * 4;
                int cx = gx + x, cy = g->oy + y;
                if (p[3] != 0 && cx >= 0 && cx < W && cy >= 0 && cy < H && (float)p[3] > fill[cy * W + cx] * 255.0f) {
                    fill[cy * W + cx] = (float)p[3] / 255.0f;
                    memcpy(rgb + (cy * W + cx) * 3, p, 3);
                }
            }
        }
    }
    /* the outline: everything within MF_OUTLINE_R of the fill, with a soft edge that follows the fill's soft edge */
    for (i = 0; i < W * H; i++) {
        bodyA[i] = -100.0f;
    }
    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            float f = fill[y * W + x];
            if (f <= 0.0f) {
                continue;
            }
            for (dy = -4; dy <= 4; dy++) {
                for (dx = -4; dx <= 4; dx++) {
                    int cx = x + dx, cy = y + dy;
                    float v = f - sqrtf((float)(dx * dx + dy * dy));
                    if (cx >= 0 && cx < W && cy >= 0 && cy < H && v > bodyA[cy * W + cx]) {
                        bodyA[cy * W + cx] = v;
                    }
                }
            }
        }
    }
    for (i = 0; i < W * H; i++) {
        float v = bodyA[i] + MF_OUTLINE_R;
        bodyA[i] = v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
    }
    /* the shadow: the fill, moved and blurred */
    {
        float sum = 0.0f;
        for (i = -8; i <= 8; i++) {
            kern[i + 8] = expf(-(float)(i * i) / (2.0f * MF_SHADOW_SIGMA * MF_SHADOW_SIGMA));
            sum += kern[i + 8];
        }
        for (i = 0; i < 17; i++) {
            kern[i] /= sum;
        }
        for (y = 0; y < H; y++) {
            for (x = 0; x < W; x++) {
                float v = 0.0f;
                for (i = -5; i <= 5; i++) {
                    int sx = x - MF_SHADOW_DX + i;
                    if (sx >= 0 && sx < W) {
                        v += kern[i + 8] * fill[y * W + sx];
                    }
                }
                tmp[y * W + x] = v;
            }
        }
        for (y = 0; y < H; y++) {
            for (x = 0; x < W; x++) {
                float v = 0.0f;
                for (i = -5; i <= 5; i++) {
                    int sy = y - MF_SHADOW_DY + i;
                    if (sy >= 0 && sy < H) {
                        v += kern[i + 8] * tmp[sy * W + x];
                    }
                }
                shadow[y * W + x] = v > 1.0f ? 1.0f : v;
            }
        }
    }
    /* fill over outline over shadow.  The disc's pictures are opaque at alpha 0x7F of 0x80. */
    for (i = 0; i < W * H; i++) {
        float b = bodyA[i], a = b + shadow[i] * (1.0f - b);
        const uint8_t *col = fill[i] > 0.0f ? rgb + i * 3 : st->outline;
        if (a <= 0.0f) {
            memcpy(out + i * 4, st->outline, 3); /* (no dark fringe when the picture is drawn larger) */
            continue;
        }
        out[i * 4 + 0] = (uint8_t)((float)col[0] * b / a + 0.5f);
        out[i * 4 + 1] = (uint8_t)((float)col[1] * b / a + 0.5f);
        out[i * 4 + 2] = (uint8_t)((float)col[2] * b / a + 0.5f);
        out[i * 4 + 3] = (uint8_t)(a * (255.0f * 127.0f / 128.0f) + 0.5f);
    }
    free(fill);
    free(rgb);
    *w = W;
    *h = H;
    return out;
}

int MenuFont_ComposeTexts(const char *dataRoot, const char *const *texts, int count,
                          unsigned char **normal, unsigned char **selected) {
    int i;

    (void)dataRoot; /* the font sits beside the port's other files, under Port_FileRoot() */
    for (i = 0; i < count; i++) {
        normal[i] = selected[i] = NULL;
    }
    if (count <= 0) {
        return 0;
    }
    if (mf_labels_load()) {
        int ok = 1;

        for (i = 0; i < count; i++) {
            const MfLabel *e = mf_label_find(texts[i] != NULL ? texts[i] : "");

            if (e == NULL) {
                ok = 0;
                break;
            }
            normal[i] = (unsigned char *)malloc(e->ns);
            selected[i] = (unsigned char *)malloc(e->ss);
            if (normal[i] == NULL || selected[i] == NULL) {
                ok = 0;
                break;
            }
            memcpy(normal[i], sLabelFile + e->no, e->ns);
            memcpy(selected[i], sLabelFile + e->so, e->ss);
        }
        if (ok) {
            return 1;
        }
        for (i = 0; i < count; i++) {
            free(normal[i]);
            free(selected[i]);
            normal[i] = selected[i] = NULL;
        }
    }
    if (!mf_load()) {
        return 0;
    }
    for (i = 0; i < count; i++) {
        int w, h;
        normal[i] = MenuFont_Compose(MF_NORMAL, texts[i], &w, &h);
        selected[i] = MenuFont_Compose(MF_SELECTED, texts[i], &w, &h);
        if (normal[i] == NULL || selected[i] == NULL || w != MF_SHEET_W || h != 32) {
            int j;
            fprintf(stderr, "bt3: options: the menu font cannot make \"%s\" (a letter is missing or it is too wide)\n",
                    texts[i] != NULL ? texts[i] : "");
            free(normal[i]);
            free(selected[i]);
            for (j = 0; j < i; j++) {
                free(normal[j]);
                free(selected[j]);
                normal[j] = selected[j] = NULL;
            }
            return 0;
        }
    }
    return 1;
}
