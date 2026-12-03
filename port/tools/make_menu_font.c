/* Cuts the options menu's lettering into the port's font file (bt3_menu_font.bin).
 *
 * This is an offline tool, not part of the game: it includes namefont.c only for style_build/style_lend, so the
 * letters and their spacing are measured by exactly the code that used to cut them while the Options screen opened.
 * The sheet files are raw 512x256 RGBA dumps made by make_menu_font.py from the USA disc's archives:
 *
 *   option normal   archive 453, section 16, entries 0 and 1   (thirteen row texts)
 *   option selected archive 453, section 16, entries 2 and 3   (the same texts, orange)
 *   stage           archive 448, section 6, entries 0..8      (64-pixel names, for letters the rows lack)
 *   main normal     archive 449, section 5, entries 0 and 1    (32-pixel main menu labels)
 *   main selected   archive 449, section 6, entries 0 and 1
 *
 * The option rows lack W, w, K, R, U and Z; the main menu's and stage select's names lend those, recoloured by
 * style_lend. The file holds only the two option styles. Its layout is documented in port/src/gs/menu_font.c.
 *
 * Usage: make_menu_font <sheet-dir> <out-file>
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The tool supplies the translation entry points namefont.c expects; it does not need any text catalogs. */
static const char *const kNoStage[36] = {0};
static const char *const kNoSong[24] = {0};
int MenuTranslation_Ensure(void) { return 1; }
const char *const *MenuTranslation_StageNames(void) { return kNoStage; }
const char *const *MenuTranslation_SongNames(void) { return kNoSong; }

#define NF_STAGE_CENTRE 0 /* style 0 is the option row style here, not a stage name */
#include "../src/gs/namefont.c"

#define ST_OPTION 0
#define ST_OPTION_SEL 1
#define ST_STAGE 2
#define ST_MAIN 3
#define ST_MAIN_SEL 4
#define ST_VALUE 5
#define ST_VALUE_SEL 6

static const char *const kStageDonors[36] = {
    "Wasteland - Noon", "Rocky Area - Noon", "Planet Namek", "Dying Namek", "World Tournament Stage - Noon",
    "Kami's Lookout", "Cell Games Arena - Evening", "Supreme Kai's World", "Hyperbolic Time Chamber",
    "City Ruins - Noon", "Mountain Road - Noon", "Islands", "Kame House", "Planet - Night", "Glacier",
    "Ruined Earth", "Outer Space", "Penguin Village", "Hell", "Desert - Noon", "King's Castle", "Muscle Tower",
    "Mount Paozu", "Wasteland - Evening", "Wasteland - Night", "Rocky Area - Evening", "Rocky Area - Night",
    "World Tournament Stage - Evening", "Cell Game - Noon", "City Ruins - Evening", "City Ruins - Night",
    "Desert - Evening", "Desert - Night", "Mountain Road - Evening", "Planet - Evening", "Random",
};
static const char *const kMainDonors[11] = {
    "Dragon History", "Ultimate Battle", "Dragon World Tour", "Duel", "Dragon Net Battle", "Evolution Z",
    "Ultimate Training", "Data Center", "Character Reference", "Options", "Shenron",
};
static const char *const kOptionNames[13] = {
    "Save/Load", "Screen", "Sound", "Controller", "Camera Type", "Screen Shake", "Screen Adjust", "Speaker",
    "Volume", "BGM Test", "Change Voice", "Control Type", "Vibration",
};
/* The centred value, control and action sheets (archive 453, sections 14 and 27). They fill the row font's missing
   F, J, X and Y, and the digits. Their own margin is not used: only their letters are lent. */
static const char *const kValueNames[15] = {
    "ON", "OFF", "Save", "Load", "Stereo", "Mono", "English", "Japanese",
    "1P", "2P", "Normal", "Custom", "Simple", "EXIT", "Default",
};

typedef struct Buf {
    unsigned char *p;
    size_t n, cap;
} Buf;

static int put(Buf *b, const void *p, size_t n) {
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 65536;
        unsigned char *q;
        while (cap < b->n + n) {
            cap *= 2;
        }
        q = (unsigned char *)realloc(b->p, cap);
        if (q == NULL) {
            return 0;
        }
        b->p = q;
        b->cap = cap;
    }
    memcpy(b->p + b->n, p, n);
    b->n += n;
    return 1;
}
static int w8(Buf *b, unsigned v) { unsigned char c = (unsigned char)v; return put(b, &c, 1); }
static int w16(Buf *b, unsigned v) { unsigned char c[2] = {(unsigned char)v, (unsigned char)(v >> 8)}; return put(b, c, 2); }
static int w32(Buf *b, uint32_t v) { unsigned char c[4] = {(unsigned char)v, (unsigned char)(v >> 8), (unsigned char)(v >> 16), (unsigned char)(v >> 24)}; return put(b, c, 4); }
static int wf32(Buf *b, float v) { uint32_t u; memcpy(&u, &v, 4); return w32(b, u); }
static void patch32(Buf *b, size_t at, uint32_t v) {
    b->p[at] = (unsigned char)v;
    b->p[at + 1] = (unsigned char)(v >> 8);
    b->p[at + 2] = (unsigned char)(v >> 16);
    b->p[at + 3] = (unsigned char)(v >> 24);
}

static uint8_t *load_sheet(const char *dir, const char *name) {
    char path[1200];
    FILE *fp;
    uint8_t *p = (uint8_t *)malloc((size_t)SHEET_W * SHEET_H * 4);

    if (p == NULL) {
        return NULL;
    }
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    fp = fopen(path, "rb");
    if (fp == NULL || fread(p, 1, (size_t)SHEET_W * SHEET_H * 4, fp) != (size_t)SHEET_W * SHEET_H * 4) {
        fprintf(stderr, "make_menu_font: cannot read %s\n", path);
        if (fp != NULL) {
            fclose(fp);
        }
        free(p);
        return NULL;
    }
    fclose(fp);
    return p;
}

static int set_sheet(int s, int index, const char *dir, const char *name) {
    uint8_t *p = load_sheet(dir, name);
    if (p == NULL) {
        return 0;
    }
    sSheet[s][index] = p;
    sSheetCount[s] = index + 1;
    return 1;
}

/* One label's two pictures, composed here so the game only has to read them.  The shipped menu has a fixed set of
   titles, values and the Back bar; cutting and composing them at Options time is what made the screen pause. */
typedef struct LabelPic {
    char text[256];
    uint32_t hash;
    unsigned char *normal;
    unsigned char *selected;
    int w, h;
} LabelPic;

#define MAX_LABELS 64

static uint32_t label_hash(const char *s) {
    uint32_t h = 2166136261u;
    while (*s != '\0') {
        h ^= (unsigned char)*s++;
        h *= 16777619u;
    }
    return h;
}

static int write_labels(const char *listPath, const char *outPath) {
    FILE *fp = fopen(listPath, "r");
    static LabelPic pics[MAX_LABELS];
    char line[300];
    static Buf b;
    size_t i;
    uint32_t at;
    int count = 0;

    if (fp == NULL) {
        fprintf(stderr, "make_menu_font: cannot read %s\n", listPath);
        return 0;
    }
    memset(pics, 0, sizeof(pics));
    while (fgets(line, sizeof(line), fp) != NULL) {
        size_t n = strlen(line);

        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[--n] = '\0';
        }
        if (n == 0) {
            continue;
        }
        for (i = 0; i < (size_t)count; i++) {
            if (strcmp(pics[i].text, line) == 0) {
                break;
            }
        }
        if (i < (size_t)count) {
            continue;
        }
        if (count >= MAX_LABELS) {
            fprintf(stderr, "make_menu_font: too many labels in %s\n", listPath);
            fclose(fp);
            return 0;
        }
        snprintf(pics[count].text, sizeof(pics[count].text), "%s", line);
        pics[count].hash = label_hash(line);
        {
            int nw = 0, nh = 0;

            pics[count].normal = NameFont_Compose(0, line, &nw, &nh);
            pics[count].selected = NameFont_Compose(1, line, &nw, &nh);
            pics[count].w = nw;
            pics[count].h = nh;
        }
        if (pics[count].normal == NULL || pics[count].selected == NULL || pics[count].w != 512 || pics[count].h != 32) {
            fprintf(stderr, "make_menu_font: the label \"%s\" cannot be composed\n", line);
            fclose(fp);
            return 0;
        }
        count++;
    }
    fclose(fp);
    if (count == 0) {
        fprintf(stderr, "make_menu_font: %s has no labels\n", listPath);
        return 0;
    }
    if (!put(&b, "BT3MLBL", 8) || !w32(&b, 1) || !w32(&b, (uint32_t)count)) {
        return 0;
    }
    at = (uint32_t)(16 + (size_t)count * 28);
    for (i = 0; i < (size_t)count; i++) {
        uint32_t size = (uint32_t)(pics[i].w * pics[i].h * 4);

        if (!w32(&b, pics[i].hash) || !w32(&b, (uint32_t)pics[i].w) || !w32(&b, (uint32_t)pics[i].h) ||
            !w32(&b, at) || !w32(&b, size)) {
            return 0;
        }
        at += size;
        if (!w32(&b, at) || !w32(&b, size)) {
            return 0;
        }
        at += size;
    }
    for (i = 0; i < (size_t)count; i++) {
        uint32_t size = (uint32_t)(pics[i].w * pics[i].h * 4);

        if (!put(&b, pics[i].normal, size) || !put(&b, pics[i].selected, size)) {
            return 0;
        }
    }
    fp = fopen(outPath, "wb");
    if (fp == NULL) {
        fprintf(stderr, "make_menu_font: cannot write %s\n", outPath);
        return 0;
    }
    if (fwrite(b.p, 1, b.n, fp) != b.n) {
        fclose(fp);
        return 0;
    }
    fclose(fp);
    fprintf(stderr, "make_menu_font: %s, %lu label pictures, %lu bytes\n", outPath, (unsigned long)count, (unsigned long)b.n);
    for (i = 0; i < (size_t)count; i++) {
        free(pics[i].normal);
        free(pics[i].selected);
    }
    return 1;
}

static int build_style(int s, const char *const *names, int count, int rowH, const char *dir, const char *prefix, int sheets) {
    char name[64];
    int i;
    for (i = 0; i < sheets; i++) {
        snprintf(name, sizeof(name), "%s%d.rgba", prefix, i);
        if (!set_sheet(s, i, dir, name)) {
            return 0;
        }
    }
    if (!style_build(s, names, count, rowH)) {
        fprintf(stderr, "make_menu_font: the %s style's names do not match its sheets\n", prefix);
        return 0;
    }
    return 1;
}

int main(int argc, char **argv) {
    static Buf b;
    const char *dir = argc > 1 ? argv[1] : NULL;
    const char *out = argc > 2 ? argv[2] : NULL;
    const char *labelList = argc > 3 ? argv[3] : NULL;
    const char *labelOut = argc > 4 ? argv[4] : NULL;
    FILE *fp;
    int s, ch, i;

    if (dir == NULL || out == NULL) {
        fprintf(stderr, "usage: %s <sheet-dir> <out-file> [<label-list> <label-out>]\n", argv[0]);
        return 2;
    }
    if (!build_style(ST_STAGE, kStageDonors, 36, 64, dir, "stage", 9) ||
        !build_style(ST_MAIN, kMainDonors, 11, 32, dir, "main", 2) ||
        !build_style(ST_MAIN_SEL, kMainDonors, 11, 32, dir, "main_sel", 2) ||
        !build_style(ST_OPTION, kOptionNames, 13, 32, dir, "option", 2) ||
        !build_style(ST_OPTION_SEL, kOptionNames, 13, 32, dir, "option_sel", 2) ||
        !build_style(ST_VALUE, kValueNames, 15, 32, dir, "value", 2) ||
        !build_style(ST_VALUE_SEL, kValueNames, 15, 32, dir, "value_sel", 2)) {
        return 1;
    }
    style_lend(&sStyle[ST_OPTION], &sStyle[ST_VALUE]);
    style_lend(&sStyle[ST_OPTION], &sStyle[ST_MAIN]);
    style_lend(&sStyle[ST_OPTION], &sStyle[ST_STAGE]);
    style_lend(&sStyle[ST_OPTION_SEL], &sStyle[ST_VALUE_SEL]);
    style_lend(&sStyle[ST_OPTION_SEL], &sStyle[ST_MAIN_SEL]);
    style_lend(&sStyle[ST_OPTION_SEL], &sStyle[ST_STAGE]);
    sState = 3; /* the styles above are the font NameFont_Compose must use */

    if (!put(&b, "BT3MFONT", 8) || !w32(&b, 1) || !w32(&b, 2) || !w32(&b, 0)) {
        return 1;
    }
    /* Record every glyph's pixel pointer, then write all pixels after the two style tables. The glyph records
       are written with a placeholder offset; patching them needs their positions. */
    {
        size_t styleAt[2], glyphAt[2][95];
        int nGlyph[2] = {0};
        for (s = 0; s < 2; s++) {
            int st = s == 0 ? ST_OPTION : ST_OPTION_SEL;
            styleAt[s] = b.n;
            w32(&b, (uint32_t)s);
            w32(&b, (uint32_t)sStyle[st].rowH);
            w8(&b, sStyle[st].outline[0]); w8(&b, sStyle[st].outline[1]); w8(&b, sStyle[st].outline[2]); w8(&b, 0);
            for (i = 0; i < 64; i++) {
                w8(&b, sStyle[st].ramp[i][0]); w8(&b, sStyle[st].ramp[i][1]); w8(&b, sStyle[st].ramp[i][2]); w8(&b, 0);
            }
            wf32(&b, sStyle[st].space);
            wf32(&b, sStyle[st].margin);
            wf32(&b, sStyle[st].centre);
            for (ch = 33; ch < 127; ch++) {
                if (sStyle[st].g[ch].px != NULL) {
                    nGlyph[s]++;
                }
            }
            w32(&b, (uint32_t)nGlyph[s]);
            for (ch = 33; ch < 127; ch++) {
                const NfGlyph *g = &sStyle[st].g[ch];
                if (g->px == NULL) {
                    continue;
                }
                glyphAt[s][ch - 33] = b.n;
                w32(&b, (uint32_t)ch);
                w32(&b, (uint32_t)(int32_t)g->w);
                w32(&b, (uint32_t)(int32_t)g->h);
                w32(&b, (uint32_t)(int32_t)g->ox);
                w32(&b, (uint32_t)(int32_t)g->oy);
                w32(&b, (uint32_t)(int32_t)g->sw);
                w32(&b, (uint32_t)(int32_t)g->sy0);
                w32(&b, (uint32_t)(int32_t)g->sy1);
                wf32(&b, g->lb);
                wf32(&b, g->rb);
                w32(&b, 0); /* offset */
                w32(&b, (uint32_t)(g->w * g->h * 4));
            }
        }
        for (s = 0; s < 2; s++) {
            int st = s == 0 ? ST_OPTION : ST_OPTION_SEL;
            for (ch = 33; ch < 127; ch++) {
                const NfGlyph *g = &sStyle[st].g[ch];
                if (g->px == NULL) {
                    continue;
                }
                patch32(&b, glyphAt[s][ch - 33] + 40, (uint32_t)b.n);
                if (!put(&b, g->px, (size_t)g->w * g->h * 4)) {
                    return 1;
                }
            }
        }
    }
    fp = fopen(out, "wb");
    if (fp == NULL) {
        fprintf(stderr, "make_menu_font: cannot write %s\n", out);
        return 1;
    }
    if (fwrite(b.p, 1, b.n, fp) != b.n) {
        fclose(fp);
        return 1;
    }
    fclose(fp);
    fprintf(stderr, "make_menu_font: %s, %lu bytes\n", out, (unsigned long)b.n);
    for (s = 0; s < 2; s++) {
        int st = s == 0 ? ST_OPTION : ST_OPTION_SEL;
        fprintf(stderr, "make_menu_font: %s:", s == 0 ? "normal" : "selected");
        for (ch = 33; ch < 127; ch++) {
            if (sStyle[st].g[ch].px != NULL) {
                fputc(ch, stderr);
            }
        }
        fputc('\n', stderr);
    }
    if (labelList != NULL || labelOut != NULL) {
        if (labelList == NULL || labelOut == NULL) {
            fprintf(stderr, "usage: %s <sheet-dir> <out-file> [<label-list> <label-out>]\n", argv[0]);
            return 2;
        }
        if (!write_labels(labelList, labelOut)) {
            return 1;
        }
    }
    return 0;
}
