/*
 * port/ps3/gs_interp3d.c with pictures made here: a camera that turns and advances, a stage, fighters whose bones hold
 * the camera, as the game's do. The picture between two steps is compared with the one that the same camera and models
 * give half way, which the game never makes: the worst distance, in GS pixels, of the corners in view.
 */
#include <fenv.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../ps3/gs_interp3d.h"

typedef struct { double m[16]; } M;
typedef struct { float x, y, z; } P;
enum { STAGE = 60, PARTS = 24, NEWEST = 64, WORDS = 1 << 16 };
static const float kOffset[2] = {1792.0f, 1824.0f};
static float sStream[3][WORDS]; /* the commands of the last picture, of this one, and the copy */
static uint32_t sAt;            /* words of this one */
static int sTurn, sFailed;

static M mul(M a, M b) {
    M o;
    int c, r;
    for (c = 0; c < 4; c++) {
        for (r = 0; r < 4; r++) {
            o.m[c * 4 + r] = a.m[r] * b.m[c * 4] + a.m[4 + r] * b.m[c * 4 + 1] + a.m[8 + r] * b.m[c * 4 + 2] + a.m[12 + r] * b.m[c * 4 + 3];
        }
    }
    return o;
}

static M turn_y(double a) { return (M){{cos(a), 0, -sin(a), 0, 0, 1, 0, 0, sin(a), 0, cos(a), 0, 0, 0, 0, 1}}; }
static M turn_x(double a) { return (M){{1, 0, 0, 0, 0, cos(a), sin(a), 0, 0, -sin(a), cos(a), 0, 0, 0, 0, 1}}; }
static M move(double x, double y, double z) { return (M){{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, x, y, z, 1}}; }

/* Clip space as the game has it: pixels of the GS times w, w the way ahead of the eye; near is a big z. */
static M projection(void) { return (M){{500, 0, 0, 0, 0, 450, 0, 0, 1792 + 256, 1824 + 224, 20, 1, 0, 0, 3e6, 0}}; }

/* What the pictures show at time t (0 the last one, 1 this one). */
typedef struct {
    double yaw, pitch, x, y, z, yaw1, pitch1, x1, y1, z1; /* where the camera is, and how far it goes in a step */
    double walk, spin;                                    /* the fighters' own way and turn in a step */
    int cut, jump, order, hidden;                         /* order: the stage's models in another one; hidden: so many are not there at 0 */
} Scene;

static M view_at(const Scene *s, double t) { /* the world as the camera sees it; the camera goes where it looks */
    M v = mul(turn_x(-(s->pitch)), mul(turn_y(-(s->yaw)), move(-s->x, -s->y, -s->z)));
    int n;
    if (s->cut && t > 0.5) {
        return mul(turn_y(-(s->yaw + 2.0)), move(-s->x - 300.0, -s->y, -s->z + 200.0));
    }
    n = (int)(t * 2.0 + 0.5); /* the same small move twice makes a step, so that half of it is known */
    while (n-- > 0) {
        v = mul(mul(turn_x(-s->pitch1 / 2), mul(turn_y(-s->yaw1 / 2), move(-s->x1 / 2, -s->y1 / 2, -s->z1 / 2))), v);
    }
    return v;
}

static M part_at(const Scene *s, int part, double t) { /* a fighter's bone in the world */
    int who = part / (PARTS / 2);
    double jump = s->jump && who == 1 && t > 0.75 ? 60.0 : 0.0;
    M body = mul(move(who * 14.0 - 7.0 + s->walk * t + jump, 0.0, 40.0), turn_y(who * 2.0 + s->spin * t));
    return mul(body, mul(move((part % 4) - 1.5, (part % 12) * 0.8, 0.0), turn_x(part * 0.3 + s->spin * 0.7 * t)));
}

static M place(int i) { return mul(move((i % 10) * 25.0 - 112.0, (i % 3) * 6.0 - 6.0, (i / 10) * 30.0 + 25.0), turn_y(i * 0.7)); }
static P corner(int k) { return (P){(k & 1) * 4.0f - 2.0f, (k & 2) * 2.0f - 2.0f, (k & 4) * 1.0f - 2.0f}; }

static void put(float *o, M a) {
    int i;
    for (i = 0; i < 16; i++) { o[i] = (float)a.m[i]; }
}

static float *load(int group, int quads) {
    float *o = &sStream[sTurn][sAt];
    sAt += (uint32_t)quads * 4 + 2;
    Interp_Load(group, o);
    return o;
}

static int stage_index(const Scene *s, int k) { return s->order ? (k * 7 + s->order) % STAGE : k; }

/* The commands of the picture at time t, 0 or 1. view: which half of a split screen. */
static void picture(const Scene *s, double t, uint32_t view) {
    M v = view_at(s, t), p = projection();
    int k, i;

    for (k = 0; k < STAGE; k++) {
        i = t > 0.5 ? stage_index(s, k) : k;
        if (t < 0.5 && i < s->hidden) {
            continue;
        }
        put(load(0, 4), mul(p, mul(v, place(i))));
        Interp_Draw(INTERP_STAGE, i < 40 ? 100 + (uint32_t)i % 5 : (uint32_t)i, view, NULL); /* five models in eight places each, and others in one */
    }
    for (i = 0; i < PARTS; i++) {
        float *o = load(0, 8);
        put(o, mul(v, part_at(s, i, t)));
        put(o + 16, mul(v, part_at(s, i ^ 1, t)));
        o = load(1, 8);
        memset(o, 0, 128);
        o[0] = (float)i;
        o[8] = cosf((float)(s->spin * t)); /* the light, which turns with it */
        put(o + 24, p); /* (as many of them as there is room for: the other half is the next group's) */
        o = load(2, 8);
        memset(o, 0, 128);
        {
            float whole[16];
            put(whole, p);
            memcpy(o, whole + 8, 32);
        }
        o[24] = 77.0f + (float)(s->spin * t);
        Interp_Draw(0, 500 + i, view, NULL);
    }
}

static void begin(int keep) {
    sTurn ^= 1;
    sAt = 0;
    Interp_Begin(keep);
}

static void screen(const float *m, P q, double *x, double *y, double *w) {
    *w = m[3] * q.x + m[7] * q.y + m[11] * q.z + m[15];
    *x = (m[0] * q.x + m[4] * q.y + m[8] * q.z + m[12]) / *w - kOffset[0];
    *y = (m[1] * q.x + m[5] * q.y + m[9] * q.z + m[13]) / *w - kOffset[1];
}

/* The worst distance between a matrix's corners and those of the truth, of the ones in view. */
static double apart(const float *got, M truth) {
    float want[16];
    double worst = 0.0;
    int k;
    put(want, truth);
    for (k = 0; k < 8; k++) {
        double x, y, w, x1, y1, w1, d;
        screen(want, corner(k), &x, &y, &w);
        if (w < 2.0 || x < 0 || x > 512 || y < 0 || y > 448) {
            continue;
        }
        screen(got, corner(k), &x1, &y1, &w1);
        d = hypot(x - x1, y - y1);
        worst = d <= worst ? worst : d == d ? d : 1e9;
    }
    return worst;
}

typedef struct { double stage, parts, wasStage, wasParts; int blended, same; } Result;

/* Both pictures and the one between. wasStage, wasParts: how far this picture is from the truth, to compare with. */
static Result run(const Scene *s, uint32_t view) {
    Result r = {0, 0, 0, 0, 0, 0};
    M v = view_at(s, 0.5), p = projection();
    const float *now;
    int k, i;

    begin(0);
    picture(s, 0.0, view);
    begin(1);
    picture(s, 1.0, view);
    memcpy(sStream[2], sStream[sTurn], sizeof(sStream[2]));
    r.blended = Interp_Blend(sStream[sTurn], sStream[2], kOffset);
    r.same = memcmp(sStream[2], sStream[sTurn], sizeof(sStream[2])) == 0;
    for (k = 0; k < STAGE; k++) {
        M truth = mul(p, mul(v, place(stage_index(s, k))));
        r.stage = fmax(r.stage, apart(&sStream[2][k * 18], truth));
        r.wasStage = fmax(r.wasStage, apart(&sStream[sTurn][k * 18], truth));
    }
    for (i = 0; i < PARTS; i++) {
        M truth = mul(p, mul(v, part_at(s, i, 0.5)));
        float got[16], own[16];
        int n;
        for (n = 0; n < 2; n++) { /* screen * bone, as the vertex program has it */
            M a, b;
            now = &sStream[n ? sTurn : 2][STAGE * 18 + i * 102];
            for (k = 0; k < 16; k++) {
                a.m[k] = now[k];
                b.m[k] = k < 8 ? now[34 + 24 + k] : now[68 + k - 8];
            }
            put(n ? own : got, mul(b, a));
        }
        if (!(s->jump && i >= PARTS / 2)) {
            r.parts = fmax(r.parts, apart(got, truth));
            r.wasParts = fmax(r.wasParts, apart(own, truth));
        }
    }
    return r;
}

static void check(const char *what, int ok) {
    sFailed += !ok;
    printf("%s  %s\n", ok ? "ok    " : "FAILED", what);
}

static double some(double most) { return ((double)rand() / RAND_MAX * 2.0 - 1.0) * most; }

static void all(void) {
    Scene still = {.yaw = 0.2, .pitch = 0.05, .y = 5, .z = -10}, s;
    Result r;
    int i, n, quiet = 0, blended = 0, asked = 0, ok;
    double stage = 0, parts = 0, wasStage = 0, wasParts = 0;

    r = run(&still, 1);
    check("nothing moves: the copy is this picture to the last bit", r.same);

    s = still;
    s.walk = 0.6;
    s.spin = 0.15;
    r = run(&s, 1);
    printf("        fighters off by %.2f px (this picture: %.1f)\n", r.parts, r.wasParts);
    check("the camera is still, the fighters move: the stage is this picture's to the last bit",
          r.blended && memcmp(sStream[2], sStream[sTurn], STAGE * 18 * 4) == 0 && r.parts < 1.5 && r.wasParts > 5.0);

    s.yaw1 = 0.12;
    s.pitch1 = 0.03;
    s.z1 = 1.5;
    r = run(&s, 1);
    printf("        the stage off by %.3f px (this picture: %.1f), the fighters by %.2f (%.1f)\n", r.stage, r.wasStage, r.parts, r.wasParts);
    check("the camera turns and advances", r.blended && r.stage < 0.1 && r.parts < 3.0 && r.wasStage > 30.0);

    s.order = 13;
    r = run(&s, 1);
    printf("        the stage off by %.3f px\n", r.stage);
    check("models in eight places each, in another order", r.blended && r.stage < 0.1);
    s.hidden = 9;
    r = run(&s, 1);
    printf("        the stage off by %.3f px\n", r.stage);
    check("models that were not in the picture before go with the camera", r.blended && r.stage < 0.1);

    s = still;
    s.walk = 0.6;
    s.jump = 1;
    s.yaw1 = 0.05;
    r = run(&s, 1);
    ok = 1;
    for (i = PARTS / 2; i < PARTS; i++) {
        ok &= memcmp(&sStream[2][STAGE * 18 + i * 102], &sStream[sTurn][STAGE * 18 + i * 102], 128) == 0;
    }
    check("a fighter somewhere else at once is there already, the rest is half way", r.blended && ok && r.stage < 0.1 && r.parts < 3.0);

    s.jump = 0;
    s.cut = 1;
    r = run(&s, 1);
    check("a cut: no picture between", !r.blended && r.same);

    { /* a split screen, one half with a cut */
        Scene other = still;
        uint32_t half;
        other.yaw1 = 0.1;
        begin(0);
        picture(&s, 0.0, 1);
        picture(&other, 0.0, 2);
        begin(1);
        picture(&s, 1.0, 1);
        half = sAt;
        picture(&other, 1.0, 2);
        memcpy(sStream[2], sStream[sTurn], sizeof(sStream[2]));
        ok = Interp_Blend(sStream[sTurn], sStream[2], kOffset);
        check("a split screen: a cut in one half, the other goes on",
              ok && memcmp(sStream[2], sStream[sTurn], half * 4) == 0 && apart(&sStream[2][half], mul(projection(), mul(view_at(&other, 0.5), place(0)))) < 0.1 &&
                  memcmp(sStream[2] + half, sStream[sTurn] + half, 64) != 0);
    }
    { /* the far backdrop: corners made anew around the camera */
        Scene t = still;
        float far[24] = {0}, want[16], *o;
        double off[2] = {0, 0};
        t.yaw1 = 0.1;
        t.x1 = 2.0;
        for (n = 0; n < 2; n++) {
            M v = view_at(&t, n), back = v;
            int c;
            begin(n);
            picture(&t, n, 1);
            /* the camera's place: -(turned back) * the move */
            for (c = 0; c < 3; c++) {
                far[c] = (float)(-(back.m[c * 4] * back.m[12] + back.m[c * 4 + 1] * back.m[13] + back.m[c * 4 + 2] * back.m[14]) + (c == 2 ? 400.0 : 30.0 * c));
            }
            o = load(0, 4);
            put(o, mul(projection(), v));
            Interp_Draw(INTERP_STAGE, 9000 + Interp_Name(far, 100), 1, far);
        }
        memcpy(sStream[2], sStream[sTurn], sizeof(sStream[2]));
        ok = Interp_Blend(sStream[sTurn], sStream[2], kOffset);
        { /* this picture's corners must land where the one half way has its own */
            M v = view_at(&t, 0.5);
            P q = {far[0], far[1], far[2]}, h;
            double x, y, w, x1, y1, w1;
            float at[3];
            int c;
            for (c = 0; c < 3; c++) {
                at[c] = (float)(-(v.m[c * 4] * v.m[12] + v.m[c * 4 + 1] * v.m[13] + v.m[c * 4 + 2] * v.m[14]) + (c == 2 ? 400.0 : 30.0 * c));
            }
            h = (P){at[0], at[1], at[2]};
            put(want, mul(projection(), v));
            screen(want, h, &x, &y, &w);
            screen(sStream[2] + (o - sStream[sTurn]), q, &x1, &y1, &w1);
            off[0] = hypot(x - x1, y - y1);
            screen(o, q, &x1, &y1, &w1);
            off[1] = hypot(x - x1, y - y1);
        }
        printf("        off by %.3f px (this picture: %.1f)\n", off[0], off[1]);
        check("the backdrop goes with the camera", ok && off[0] < 0.2);
    }

    for (i = 0; i < 1500; i++) { /* cameras of all kinds, up to a seventh of a turn in a step */
        double fast = pow(10.0, some(1.5) - 1.5);
        s = (Scene){.yaw = some(0.6), .pitch = some(0.3), .x = some(20), .y = some(10) + 5, .z = some(20) - 20, .yaw1 = some(0.9) * fast, .pitch1 = some(0.3) * fast,
                    .x1 = some(4) * fast, .y1 = some(2) * fast, .z1 = some(6) * fast, .walk = some(1.0), .spin = some(0.3), .order = rand() % STAGE, .hidden = rand() % 20};
        r = run(&s, 1);
        asked++;
        if (r.blended) {
            blended++;
            stage = fmax(stage, r.stage);
            parts = fmax(parts, r.parts);
            wasStage = fmax(wasStage, r.wasStage);
            wasParts = fmax(wasParts, r.wasParts);
        }
        quiet += !r.blended && r.wasStage < 60.0;
    }
    printf("        %d of %d blended; at worst the stage off by %.3f px (this picture: %.0f), the fighters by %.1f (%.0f); %d slow ones without\n", blended, asked, stage, wasStage, parts, wasParts, quiet);
    check("cameras at random: the stage where the camera half way sees it, and no cut where it is slow", stage < 0.5 && quiet == 0 && blended > asked / 2);

    { /* numbers that are none: whatever comes out, nothing is written elsewhere and it ends */
        static const uint32_t bad[6] = {0x7FC00000u, 0x7F800000u, 0xFF800000u, 0, 0x7F7FFFFFu, 1};
        uint32_t end = 0;
        for (i = 0; i < 2000; i++) {
            for (n = 0; n < 2; n++) {
                int k;
                begin(n);
                picture(&s, n, 1);
                end = sAt;
                for (k = 0; k < 40; k++) {
                    memcpy(&sStream[sTurn][(uint32_t)rand() % sAt], &bad[rand() % 6], 4);
                }
            }
            memset(sStream[2], 0x55, sizeof(sStream[2]));
            Interp_Blend(sStream[sTurn], sStream[2], kOffset);
            for (; end < WORDS && ((uint32_t *)sStream[2])[end] == 0x55555555u; end++) {
            }
            if (end != WORDS) {
                break;
            }
        }
        check("infinities and the like in the constants", i == 2000);
    }
    begin(0);
    picture(&still, 1.0, 1);
    check("nothing before: no picture between", !Interp_Blend(sStream[sTurn], sStream[2], kOffset));
    begin(1);
    for (i = 0; i < INTERP_DRAWS + 5; i++) {
        Interp_Draw(INTERP_STAGE, 1, 1, NULL);
    }
    check("more draws than there is room for: none", !Interp_Blend(sStream[sTurn], sStream[2], kOffset));
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    Interp_Init(calloc(1, Interp_MemorySize()));
    printf("%u KB of its own\nrounding to the nearest\n", Interp_MemorySize() >> 10);
    all();
    fesetround(FE_TOWARDZERO); /* as the game's threads */
    printf("rounding towards nought\n");
    all();
    return sFailed != 0;
}
