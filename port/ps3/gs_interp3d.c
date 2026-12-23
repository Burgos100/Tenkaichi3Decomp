/*
 * The picture between two steps of the game (setting fps60; docs/ps3/rendimiento.md). The game computes 30 pictures a
 * second. When picture n is done, its commands for the RSX are run again with the matrices half way from those of n - 1.
 * gs_rsx3d.c says here, as it writes the commands of a picture, where each group of the vertex programs' constants went
 * and which model each draw is of; Interp_Blend then changes those constants in a copy of the commands.
 *
 * The rules are those of the PC's port/src/gs/gs_draw.c ("in-between pictures"), found there by looking at many fights.
 * Differences: a model that stays in video memory is known by its place there, not by its vertices; and what needs the
 * models' vertices (too slow to read there) goes by the camera's matrices: whether the camera cut is asked of points
 * all over the screen and not of the scenery's corners. shortcut: whether the camera goes through the ground between
 * the two pictures is not asked, which needs the triangles; if a dark sheet shows for one picture, that is it.
 *
 * Not blended: what the game transforms itself (effects, HUD).
 */
#include <math.h>
#include <stdint.h>
#include <string.h>
#include "gs_interp3d.h"

#define CUT 300.0f /* GS pixels the camera alone may move the picture in a step; more is a cut */
#define SCREENS 32
#define VIEWS 8

typedef struct { uint32_t name, view, kind, at[INTERP_GROUPS]; float rep[3]; } Draw; /* at: the constants, in the commands */
typedef struct { uint32_t at; uint16_t draw, group; } Load;                         /* draw: the first that uses them */
typedef struct { Draw draw[INTERP_DRAWS]; Load load[INTERP_DRAWS * INTERP_GROUPS]; uint32_t draws, loads, full; } Picture;
struct InterpMemory { Picture picture[2]; uint16_t bucket[4096], chain[INTERP_DRAWS]; int16_t pair[INTERP_DRAWS]; uint8_t used[INTERP_DRAWS], asked[INTERP_DRAWS], several[INTERP_DRAWS], still[INTERP_DRAWS]; };

static InterpMemory *sMem;
static Picture *sNow, *sWas; /* the picture being written; the one before */
static uint32_t sAt[INTERP_GROUPS];

/* What is known of a view: the picture's two halves on a split screen have a camera each, and a fighter's shadow is
   drawn with one of its own. */
typedef struct {
    uint32_t id, screens;
    int cut, agreed, inBones;
    double change[16], half[16];  /* previous clip position = change * this one, of what stands still; and half of the way */
    float moved;                  /* GS pixels the camera alone moved the picture */
    struct { float now[16], mid[16]; int scenery; } screen[SCREENS]; /* the screen matrices met, and those of the picture between */
    struct { float now[16], mid[16], went[3]; int known; } back; /* the same for the backdrop, and the camera's way as its corners have it */
} View;
static View sView[VIEWS];
static uint32_t sViews;

static const float *consts(uint32_t at) { return (const float *)(uintptr_t)at; }

uint32_t Interp_MemorySize(void) { return sizeof(InterpMemory); }

void Interp_Init(InterpMemory *memory) {
    sMem = memory;
    memset(sMem, 0, sizeof(*sMem));
    sNow = &sMem->picture[0];
    sWas = &sMem->picture[1];
}

/* A picture's commands begin. keep = 0: nothing can be blended with the one before (a step was not drawn, the models
   are somewhere else now). */
void Interp_Begin(int keep) {
    Picture *p = sWas;

    sWas = sNow;
    sNow = p;
    sNow->draws = sNow->loads = sNow->full = 0;
    if (!keep) {
        sWas->draws = 0;
    }
}

/* Constants from 8 * group on, as many as the program has of the eight, were written at `values`, in the commands. */
void Interp_Load(int group, const void *values) {
    if (sNow->loads == INTERP_DRAWS * INTERP_GROUPS) {
        sNow->full = 1;
        return;
    }
    sAt[group] = (uint32_t)(uintptr_t)values;
    sNow->load[sNow->loads++] = (Load){sAt[group], (uint16_t)sNow->draws, (uint16_t)group};
}

/* A draw with the constants written last. name: the same number for the same model in every picture; rep: a corner of
   it, where the vertices are at hand (NULL: they are not). */
void Interp_Draw(int kind, uint32_t name, uint32_t view, const float *rep) {
    Draw *d = &sNow->draw[sNow->draws];

    if (sNow->draws == INTERP_DRAWS) {
        sNow->full = 1;
        return;
    }
    d->name = name * 8 + (uint32_t)kind;
    d->view = view;
    d->kind = (uint32_t)kind;
    memcpy(d->at, sAt, sizeof(sAt));
    d->rep[0] = d->rep[1] = d->rep[2] = 0.0f;
    if (rep != NULL) {
        memcpy(d->rep, rep, sizeof(d->rep));
    }
    sNow->draws++;
}

/* A name for what is made anew in each picture: the number of its corners and the first of them. */
uint32_t Interp_Name(const float *vertices, uint32_t count) {
    uint32_t h = count, w[24], i;

    memcpy(w, vertices, sizeof(w));
    for (i = 0; i < 24; i++) {
        h = (h ^ w[i]) * 16777619u;
    }
    return h;
}

/* ---- matrices, four columns ---- */
static void mul(const double *a, const double *b, double *o) {
    int c, r;

    for (c = 0; c < 4; c++) {
        for (r = 0; r < 4; r++) {
            o[c * 4 + r] = a[r] * b[c * 4] + a[4 + r] * b[c * 4 + 1] + a[8 + r] * b[c * 4 + 2] + a[12 + r] * b[c * 4 + 3];
        }
    }
}

static int inverse(const double *m, double *o) {
    double a[4][8];
    int i, j, k;

    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            a[i][j] = m[j * 4 + i];
            a[i][4 + j] = i == j;
        }
    }
    for (i = 0; i < 4; i++) {
        int piv = i;
        double d;

        for (k = i + 1; k < 4; k++) {
            if (fabs(a[k][i]) > fabs(a[piv][i])) { piv = k; }
        }
        if (!(fabs(a[piv][i]) > 1e-300)) {
            return 0;
        }
        for (j = 0; piv != i && j < 8; j++) { double x = a[i][j]; a[i][j] = a[piv][j]; a[piv][j] = x; }
        d = 1.0 / a[i][i];
        for (j = 0; j < 8; j++) { a[i][j] *= d; }
        for (k = 0; k < 4; k++) {
            d = a[k][i];
            for (j = 0; k != i && j < 8; j++) { a[k][j] -= d * a[i][j]; }
        }
    }
    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            o[j * 4 + i] = a[i][4 + j];
        }
    }
    return 1;
}

/* The matrix that applied twice is `a` (Denman and Beavers): half of the camera's move. 0: a turn of half a circle. */
static int square_root(const double *a, double *y) {
    double z[16], yi[16], zi[16], check[16], err, mag;
    int i, it;

    memcpy(y, a, 16 * sizeof(double));
    for (i = 0; i < 16; i++) {
        z[i] = i % 5 == 0;
    }
    for (it = 0; it < 24; it++) {
        if (!inverse(y, yi) || !inverse(z, zi)) {
            return 0;
        }
        err = mag = 0.0;
        for (i = 0; i < 16; i++) {
            double next = 0.5 * (y[i] + zi[i]);
            err += fabs(next - y[i]);
            mag += fabs(next);
            y[i] = next;
            z[i] = 0.5 * (z[i] + yi[i]);
        }
        if (err <= mag * 1e-14) {
            break;
        }
    }
    mul(y, y, check);
    for (err = mag = 0.0, i = 0; i < 16; i++) {
        err += fabs(check[i] - a[i]);
        mag += fabs(a[i]);
    }
    return err <= mag * 1e-6;
}

/* Where the camera of a screen matrix stands: the one point it sends to "at the eye". */
static int camera_place(const double *screen, double *c) {
    double inv[16];

    if (!inverse(screen, inv) || !(fabs(inv[11]) > 1e-300)) {
        return 0;
    }
    c[0] = inv[8] / inv[11];
    c[1] = inv[9] / inv[11];
    c[2] = inv[10] / inv[11];
    return 1;
}

/* A bone half way: the average of the two, each axis given back its length (the average of two directions is shorter
   than either). around: its place is as seen from the camera, and goes around it, not through the chord. */
static void bone_between(const float *was, const float *now, int around, float *o) {
    int col, k;

    for (col = 0; col < 4; col++, was += 4, now += 4, o += 4) {
        for (k = 0; k < 4; k++) {
            o[k] = was[k] + (now[k] - was[k]) * 0.5f;
        }
        if (col < 3 || around) {
            float a = was[0] * was[0] + was[1] * was[1] + was[2] * was[2], b = now[0] * now[0] + now[1] * now[1] + now[2] * now[2];
            float m = o[0] * o[0] + o[1] * o[1] + o[2] * o[2];

            if (m > 1e-24f && a > 1e-24f && b > 1e-24f) {
                float want = (sqrtf(a) + sqrtf(b)) * 0.5f, f = want / sqrtf(m);
                for (k = 0; f < 3.3f && k < 3; k++) {
                    o[k] *= f;
                }
            }
        }
    }
}

/* ---- the two pictures ---- */
/* The draw's screen matrix, which program 0's constants have across two groups. */
static void screen_of(const Draw *d, float *m) {
    if (d->kind == INTERP_STAGE || d->kind == INTERP_SHADOW) {
        memcpy(m, consts(d->at[0]), 64);
    } else {
        memcpy(m, consts(d->at[1]) + 6 * 4, 32);
        memcpy(m + 8, consts(d->at[2]), 32);
    }
}

static int is_model(const Draw *d) { return d->kind < INTERP_STAGE; }

/* Whether a model's bones are to the bit as they were. (The stage has none: its models stand still.) */
static int stands(const Draw *a, const Draw *b) {
    return a->kind == INTERP_STAGE || (is_model(a) && memcmp(consts(a->at[0]), consts(b->at[0]), 128) == 0 && memcmp(consts(a->at[1]), consts(b->at[1]), 32) == 0);
}

static float distance(const float *a, const float *b, int n) {
    float d = 0.0f;
    int i;

    for (i = 0; i < n; i++) {
        d += fabsf(a[i] - b[i]);
    }
    return d;
}

static View *view_of(uint32_t id) {
    uint32_t i;

    for (i = 0; i < sViews; i++) {
        if (sView[i].id == id) {
            return &sView[i];
        }
    }
    return NULL;
}

static float apart(const Draw *d, const Draw *p) {
    float dist = distance(consts(d->at[0]), consts(p->at[0]), is_model(d) ? 32 : 16);

    if (d->kind == INTERP_SHADOW) { /* whose it is: the shadow's camera */
        dist += distance(consts(d->at[1]) + 16, consts(p->at[1]) + 16, 16);
    }
    return dist;
}

/* 1. The same model in the picture before; of several (a rock used in many places) the one that is nearest. `several`:
   there was a choice, in either picture. `still`: it is where it was. */
static void find_pairs(void) {
    uint32_t i, j;

    memset(sMem->bucket, 0xFF, sizeof(sMem->bucket));
    memset(sMem->used, 0, sWas->draws);
    memset(sMem->asked, 0, sWas->draws);
    for (i = sWas->draws; i-- > 0;) { /* (backwards: a chain has the draws in their order) */
        uint32_t b = (sWas->draw[i].name ^ sWas->draw[i].view) * 2654435761u >> 20;
        sMem->chain[i] = sMem->bucket[b];
        sMem->bucket[b] = (uint16_t)i;
    }
    for (i = 0; i < sNow->draws; i++) {
        const Draw *d = &sNow->draw[i];
        float best = -1.0f; /* (most have one partner, and nothing to compare) */
        int found = -1, had = 0;

        for (j = sMem->bucket[(d->name ^ d->view) * 2654435761u >> 20]; j != 0xFFFF; j = sMem->chain[j]) {
            const Draw *p = &sWas->draw[j];
            float dist;

            if (p->name != d->name || p->view != d->view) {
                continue;
            }
            had++;
            sMem->asked[j] += sMem->asked[j] < 2;
            if (sMem->used[j] && d->kind != INTERP_SHADOW) {
                continue;
            }
            if (found < 0) {
                found = (int)j;
                continue;
            }
            if (best < 0.0f) {
                best = apart(d, &sWas->draw[found]);
            }
            dist = apart(d, p);
            if (dist < best) {
                found = (int)j;
                best = dist;
            }
        }
        if (found >= 0) {
            sMem->used[found] = 1;
        }
        sMem->pair[i] = (int16_t)found;
        sMem->several[i] = had > 1;
    }
    for (i = 0; i < sNow->draws; i++) {
        sMem->several[i] |= sMem->pair[i] >= 0 && sMem->asked[sMem->pair[i]] > 1;
        sMem->still[i] = sMem->pair[i] >= 0 && stands(&sNow->draw[i], &sWas->draw[sMem->pair[i]]);
    }
}

/* Whether the camera's change is what became of a screen matrix. */
static int goes_with(const View *v, const float *now, const float *was) {
    double m[16], should[16], err = 0.0, mag = 0.0;
    int i;

    for (i = 0; i < 16; i++) {
        m[i] = now[i];
    }
    mul(v->change, m, should);
    for (i = 0; i < 16; i++) {
        err += fabs(should[i] - was[i]);
        mag += fabs(was[i]);
    }
    return err <= mag * 0.002;
}

/* 2. The camera's change. For what stands still a screen matrix is camera * place, so the previous one is D * this one
   with one D for all: taken from one model, believed when another agrees; from those that had a choice of partners only
   if there are no others. (In double precision: the inverse of a
   projection is good to a part in a thousand in single, and corners near the eye came out behind it.) */
static void find_camera(View *v, int several) {
    int tries = 0;
    uint32_t a, b;

    for (a = 0; a < sNow->draws && tries < 8 && !v->agreed; a++) {
        const Draw *c = &sNow->draw[a];
        double now[16], was[16], inv[16];
        float m[16], p[16];
        int i;

        if (c->view != v->id || sMem->pair[a] < 0 || sMem->several[a] > several || !sMem->still[a]) {
            continue;
        }
        screen_of(c, m);
        screen_of(&sWas->draw[sMem->pair[a]], p);
        for (i = 0; i < 16; i++) {
            now[i] = m[i];
            was[i] = p[i];
        }
        if (!inverse(now, inv)) {
            continue;
        }
        tries++;
        mul(was, inv, v->change);
        for (b = a + 1; b < sNow->draws; b++) {
            const Draw *d = &sNow->draw[b];

            if (d->view != v->id || sMem->pair[b] < 0 || sMem->several[b] > several || !sMem->still[b]) {
                continue;
            }
            screen_of(d, m);
            screen_of(&sWas->draw[sMem->pair[b]], p);
            v->agreed = goes_with(v, m, p);
            break; /* (one witness for each) */
        }
    }
    v->agreed = v->agreed && square_root(v->change, v->half);
    for (a = 0; v->agreed && a < sNow->draws; a++) { /* a rock paired with its neighbour: it goes with the camera */
        const Draw *c = &sNow->draw[a];
        float m[16], p[16];

        if (c->view == v->id && c->kind == INTERP_STAGE && sMem->several[a] && sMem->pair[a] >= 0) {
            screen_of(c, m);
            screen_of(&sWas->draw[sMem->pair[a]], p);
            if (!goes_with(v, m, p)) {
                sMem->pair[a] = -1;
            }
        }
    }
}

/* Where a model's joint lands on the GS screen, in pixels; its w. */
static float joint(const Draw *d, float *x, float *y) {
    const float *bone = consts(d->at[0]), *m = consts(d->at[1]) + 6 * 4, *n = consts(d->at[2]); /* screen_of, not copied */
    float s[4];
    int i;

    for (i = 0; i < 4; i++) {
        s[i] = m[i] * bone[12] + m[4 + i] * bone[13] + n[i] * bone[14] + n[4 + i];
    }
    *x = s[0] / s[3];
    *y = s[1] / s[3];
    return s[3];
}

/* 3. Is it a cut? How far the camera's change takes points all over the screen, as far as the fighters, twice and eight
   times that. A point there is the clip position whose place in the world has 1 as its last number. */
static void ask_cut(View *v, const float *offset) {
    double now[16], inv[16];
    float move[27], depth = 0.0f, m[16];
    uint32_t i, n = 0, far = 0, parts = 0, big = 0;
    int k;

    for (i = 0; i < sNow->draws; i++) { /* the fighters: did their parts go far, or to quite another distance? */
        const Draw *d = &sNow->draw[i], *p;
        float x, y, w, x0, y0, w0;

        if (d->view != v->id || d->kind > 1 || sMem->pair[i] < 0) {
            continue;
        }
        p = &sWas->draw[sMem->pair[i]];
        if (!sMem->still[i] && (w = joint(d, &x, &y)) > 1.0f) {
            w0 = joint(p, &x0, &y0);
            parts++;
            big += !(w0 > 1.0f) || fabsf(x - x0) > 160.0f || fabsf(y - y0) > 120.0f || w > w0 * 1.7f || w0 > w * 1.7f;
            depth = depth == 0.0f || w < depth ? w : depth;
        }
    }
    if (v->agreed) {
        for (i = 0; i < sNow->draws && !(sNow->draw[i].view == v->id && sMem->pair[i] >= 0 && sMem->still[i]); i++) {
        }
        screen_of(&sNow->draw[i], m);
        for (k = 0; k < 16; k++) {
            now[k] = m[k];
        }
        inverse(now, inv); /* (find_camera has done it) */
        if (depth == 0.0f) {
            depth = 32.0f;
        }
        for (k = 0; k < 27; k++) {
            float x = (float)(k % 3) * 200.0f + 56.0f, y = (float)(k / 3 % 3) * 160.0f + 64.0f, w = depth * (k < 9 ? 1.0f : k < 18 ? 2.0f : 8.0f);
            double c[4] = {(x + offset[0]) * w, (y + offset[1]) * w, 0.0, w}, p[4], dx, dy;
            int r;

            c[2] = (1.0 - inv[3] * c[0] - inv[7] * c[1] - inv[15] * c[3]) / inv[11];
            for (r = 0; r < 4; r++) {
                p[r] = v->change[r] * c[0] + v->change[4 + r] * c[1] + v->change[8 + r] * c[2] + v->change[12 + r] * c[3];
            }
            dx = fabs(p[0] / p[3] - c[0] / w);
            dy = fabs(p[1] / p[3] - c[1] / w);
            move[n] = !(p[3] > w * 0.05) || !(dx + dy < 1e6) ? 1e6f : (float)(dx > dy ? dx : dy);
            far += move[n++] > CUT;
        }
        for (i = 1; i < n; i++) {
            float x = move[i];
            uint32_t j;

            for (j = i; j > 0 && move[j - 1] > x; j--) { move[j] = move[j - 1]; }
            move[j] = x;
        }
        v->moved = n != 0 ? move[n / 2] : 0.0f;
    }
    v->cut = (v->agreed ? far * 2 > n || v->moved > 250.0f : parts >= 6 && big * 2 > parts) ||
             (parts >= 6 && big * 10 >= parts * 9 && v->moved > 120.0f);
}

/* 4. A part that went most of the screen is somewhere else now: it is shown there at once. And do the bones of what moves
   hold places as seen from the camera (the fighters' do: their screen matrix never changes)? */
static void ask_jumps(View *v) {
    uint32_t i, same = 0, other = 0;

    for (i = 0; i < sNow->draws; i++) {
        const Draw *d = &sNow->draw[i], *p;
        float x, y, x0, y0, m[16], q[16];

        if (d->view != v->id || !is_model(d) || sMem->pair[i] < 0) {
            continue;
        }
        p = &sWas->draw[sMem->pair[i]];
        if (sMem->still[i]) {
            continue;
        }
        if (joint(d, &x, &y) > 1.0f && joint(p, &x0, &y0) > 1.0f && (fabsf(x - x0) > 350.0f + 1.5f * v->moved || fabsf(y - y0) > 300.0f + 1.5f * v->moved)) {
            sMem->pair[i] = -1;
            continue;
        }
        screen_of(d, m);
        screen_of(p, q);
        if (memcmp(m, q, 64) == 0) { same++; } else { other++; }
    }
    v->inBones = v->agreed && same > 8 && same > other * 4 && v->moved > 0.5f;
}

/* The scenery's far backdrop has its corners made anew around the camera, in every picture: it goes with it. Its screen
   matrix in the picture between, which moves this picture's corners to where that one's camera stands; NULL: it is not
   the backdrop. */
static const float *follows(View *v, const Draw *d) {
    float now[16], way, size = 0.0f;
    uint32_t i;
    int k;

    if (d->rep[0] == 0.0f && d->rep[1] == 0.0f && d->rep[2] == 0.0f) {
        return NULL;
    }
    screen_of(d, now);
    if (!v->back.known || memcmp(v->back.now, now, 64) != 0) {
        double m[16], n[16], here[3], before[3], half[3];

        for (k = 0; k < 16; k++) {
            m[k] = now[k];
        }
        memcpy(v->back.now, now, 64);
        v->back.known = 1;
        mul(v->change, m, n);
        k = camera_place(m, here) && camera_place(n, before);
        mul(v->half, m, n);
        if (!k || !camera_place(n, half)) {
            here[0] = here[1] = here[2] = before[0] = before[1] = before[2] = half[0] = half[1] = half[2] = 0.0;
        }
        for (k = 0; k < 3; k++) {
            v->back.went[k] = (float)(here[k] - before[k]);
        }
        for (k = 0; k < 16; k++) {
            v->back.mid[k] = (float)(k < 12 ? n[k] : n[k - 12] * (half[0] - here[0]) + n[k - 8] * (half[1] - here[1]) + n[k - 4] * (half[2] - here[2]) + n[k]);
        }
    }
    way = fabsf(v->back.went[0]) + fabsf(v->back.went[1]) + fabsf(v->back.went[2]);
    for (k = 0; k < 3; k++) {
        size += fabsf(d->rep[k]);
    }
    for (i = 0; way > 1e-4f && i < sWas->draws; i++) {
        const Draw *p = &sWas->draw[i];
        float e = 0.0f;

        if (p->kind != d->kind || p->view != d->view || sMem->used[i] || (p->rep[0] == 0.0f && p->rep[1] == 0.0f && p->rep[2] == 0.0f)) {
            continue;
        }
        for (k = 0; k < 3; k++) {
            e += fabsf(d->rep[k] - p->rep[k] - v->back.went[k]);
        }
        if (e < 0.02f * way + 1e-3f * size && e < 0.5f * way) {
            return v->back.mid;
        }
    }
    return NULL;
}

/* 5. The screen matrix of the picture between: the scenery's goes half of the camera's move (the average of two turns
   is a picture that is too small); one that is not of the scenery is the average. NULL: this picture's. */
static const float *screen_between(View *v, const Draw *d, const Draw *p) {
    float now[16], was[16];
    double m[16], mid[16];
    uint32_t i;
    int k;

    screen_of(d, now);
    for (i = 0; i < v->screens; i++) {
        if (memcmp(v->screen[i].now, now, 64) == 0) {
            return p != NULL || v->screen[i].scenery ? v->screen[i].mid : NULL;
        }
    }
    if (p == NULL && !(d->kind == INTERP_STAGE && v->agreed)) {
        return NULL;
    }
    if (i == SCREENS) { /* the last one's place, again and again */
        i = --v->screens;
    }
    if (p != NULL) {
        screen_of(p, was);
    }
    memcpy(v->screen[i].now, now, 64);
    v->screen[i].scenery = v->agreed && (p == NULL || goes_with(v, now, was));
    if (p != NULL && memcmp(now, was, 64) == 0) { /* to the last bit: it lies over others */
        memcpy(v->screen[i].mid, now, 64);
        return v->screen[v->screens++].mid;
    }
    if (v->screen[i].scenery) {
        for (k = 0; k < 16; k++) {
            m[k] = now[k];
        }
        mul(v->half, m, mid);
        for (k = 0; k < 16; k++) {
            v->screen[i].mid[k] = (float)mid[k];
        }
    } else {
        for (k = 0; k < 16; k++) {
            v->screen[i].mid[k] = was[k] + (now[k] - was[k]) * 0.5f;
        }
    }
    return v->screen[v->screens++].mid;
}

static void average(const float *was, const float *now, int n, float *o) {
    int i;

    for (i = 0; i < n; i++) {
        o[i] = was[i] + (now[i] - was[i]) * 0.5f;
    }
}

/* Changes the constants in a copy of this picture's commands: what is at `from` is at `to` there. offset: XYOFFSET, in
   pixels. 0: there is no picture between (a cut, nothing before). */
int Interp_Blend(const void *from, void *to, const float offset[2]) {
    uint32_t i, good = 0, cuts = 0, blended = 0;

    if (sNow->draws == 0 || sWas->draws == 0 || sNow->full || sWas->full) {
        return 0;
    }
    find_pairs();
    sViews = 0;
    for (i = 0; i < sNow->draws; i++) {
        if (view_of(sNow->draw[i].view) == NULL && sViews < VIEWS) {
            View *v = &sView[sViews++];

            v->id = sNow->draw[i].view;
            v->screens = 0;
            v->cut = v->agreed = v->inBones = v->back.known = 0;
            v->moved = 0.0f;
        }
    }
    for (i = 0; i < sViews; i++) {
        find_camera(&sView[i], 0);
        if (!sView[i].agreed) {
            find_camera(&sView[i], 1);
        }
        ask_cut(&sView[i], offset);
        if (sView[i].cut) {
            cuts++;
        } else {
            ask_jumps(&sView[i]);
            good += (uint32_t)sView[i].agreed;
        }
    }
    if (cuts != 0 && good == 0) { /* the shots of a transformation, before a backdrop */
        return 0;
    }
    for (i = 0; i < sNow->loads; i++) {
        const Load *l = &sNow->load[i];
        const Draw *d = &sNow->draw[l->draw], *p;
        const float *now = consts(l->at), *was, *mid;
        float *o = (float *)((uint8_t *)to + ((const uint8_t *)now - (const uint8_t *)from));
        View *v;

        if (l->draw >= sNow->draws || (v = view_of(d->view)) == NULL || v->cut) {
            continue;
        }
        p = sMem->pair[l->draw] >= 0 ? &sWas->draw[sMem->pair[l->draw]] : NULL;
        was = p != NULL ? consts(p->at[l->group]) : NULL;
        blended += p != NULL;
        if (d->kind == INTERP_STAGE) {
            mid = p == NULL && v->agreed ? follows(v, d) : NULL;
            if (mid != NULL || (mid = screen_between(v, d, p)) != NULL) {
                memcpy(o, mid, 64);
            }
        } else if (d->kind == INTERP_SHADOW) {
            if (p != NULL && l->group == 0 && (mid = screen_between(v, d, p)) != NULL) {
                memcpy(o, mid, 64);
            } else if (p != NULL && l->group == 1) {
                average(was + 16, now + 16, 16, o + 16);
            }
        } else if (l->group == 0) {
            if (p != NULL && !sMem->still[l->draw]) {
                float m[16], q[16];
                int around = 0;

                if (v->inBones) {
                    screen_of(d, m);
                    screen_of(p, q);
                    around = memcmp(m, q, 64) == 0;
                }
                bone_between(was, now, around, o);
                bone_between(was + 16, now + 16, around, o + 16);
            }
        } else {
            mid = screen_between(v, d, p);
            if (l->group == 1 && p != NULL) { /* pivots, and the light that turns with the model */
                average(was, now, 24, o);
            }
            if (mid != NULL) {
                memcpy(l->group == 1 ? o + 24 : o, l->group == 1 ? mid : mid + 8, 32);
            }
        }
    }
    return blended != 0;
}
