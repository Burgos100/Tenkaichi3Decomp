/*
 * port/ps3/ps3video.c with a chip and a display made here, in simulated time: which picture is on the screen in every
 * blank, how long after the step that made it, and that nothing is drawn in a buffer that is on the screen or about to
 * be. The game's steps last one blank (menus) or two (a fight) by its own clock, which does not know of the display's.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <rsx/rsx.h>
#include <sys/memory.h>
#include <sys/systime.h>
#include <sysmodule/sysmodule.h>
#include <sysutil/sysutil.h>
#include <sysutil/video.h>

static uint32_t sRing[7 * 1024 * 1024 / 4] __attribute__((aligned(4096)));
static void sim_sleep(unsigned us);
#define sysMMapperAllocateAddress(size, flags, align, out) (*(out) = 1, 0)
#define sysMMapperSearchAndMap(base, id, prot, out) (*(out) = (uint32_t)(uintptr_t)sRing, 0)
#define sysGetTimebaseFrequency() 79800000ull
#define usleep sim_sleep
#define sysGetSystemTime() ((uint64_t)sNow)
static long sNow;
#include "../../ps3/ps3video.h"
#include "../../ps3/ps3video.c"

enum { BLANK = 16683, OPS = 4096 };
enum { DRAW, WAIT, FLIP, WRITE, STAMP };
typedef struct { int what, step, at, picture; uint32_t value; long cost; } Op;

static Op sOp[OPS];
static int sQueuedOps, sSent, sDone;                   /* written by the PPU, given to the chip, carried out */
static long sChip, sBlankAt;                           /* the time the chip is free at, the next blank */
static uint32_t sLabel[1024];
static long sStamp[256];
static int sHolds[8];                                  /* the picture each buffer holds: 2 * step, or 1 less: the one between */
static int sOnScreen = -1, sNext = -1, sPictureShown, sFlipDone;
static int sTurned;                                    /* that blank has come */
static int sDrawing = -1;                              /* the buffer the chip draws in, */
static long sDrawingEnds;                              /* until then */
static long sStepAt[100000];
static gcmContextData sCtxSim;
static int sSetting, sBad, sStep;
static int sStalls;                                    /* the chip waits in a flip's command for the blank: not known of the real one */
static gcmControlRegister sControl;
unsigned gPortVBlanks;
int gRsx3dPair;

/* What was seen. */
static int sBlanks, sFresh, sBetweens;
static long sLagSum, sLagMost;
static int sLags;
static long sFlipAt;

static void bad(const char *what) {
    if (sBad++ < 5) {
        printf("        at %ld ms: %s\n", sNow / 1000, what);
    }
}

static void flip(int buffer) {
    if (sNext >= 0) {
        bad("a flip before the last one is on the screen");
    }
    sNext = buffer;
}

/* What a flip asked for, on the screen from this blank on. */
static void show(long at) {
    if (sNext < 0) {
        return;
    }
    if (sNext == sDrawing && sDrawingEnds > at) {
        bad("a picture is shown before it is drawn");
    }
    sOnScreen = sNext;
    sNext = -1;
    sFlipDone = 1;
    sFlipAt = at;
    sLabel[1 * 4] = 0;
    if (sHolds[sOnScreen] < sPictureShown) {
        bad("pictures in the wrong order");
    }
    if (sHolds[sOnScreen] > sPictureShown) {
        sPictureShown = sHolds[sOnScreen];
        sFresh++;
        if (sPictureShown & 1) {
            sBetweens++;
        } else {
            long lag = at - sStepAt[sPictureShown / 2];
            sLagSum += lag;
            sLags++;
            sLagMost = lag > sLagMost ? lag : sLagMost;
        }
    }
}

/* The chip and the display up to now. */
static void run(void) {
    for (;;) {
        Op *o = &sOp[sDone % OPS];
        long at = sDone < sSent ? sChip : sNow + 1;

        if (sDone < sSent && ((o->what == WAIT && sLabel[o->at * 4] != o->value) || (o->what == FLIP && sStalls && !sTurned))) {
            at = sNow + 1; /* until a blank */
        }
        if (sBlankAt <= sNow && sBlankAt <= at) {
            long t = sBlankAt;
            sBlanks++;
            sBlankAt += BLANK;
            sTurned = sDone < sSent && o->what == FLIP && sStalls && sChip <= t;
            show(t);
            if (sDone < sSent && (o->what == WAIT || o->what == FLIP) && sChip < t) {
                sChip = t;
            }
            continue;
        }
        if (at > sNow) {
            if (sDone == sSent && sChip < sNow) {
                sChip = sNow;
            }
            return;
        }
        if (o->what == DRAW) {
            if (o->at >= 0) {
                if (o->at == sOnScreen || o->at == sNext) {
                    bad("a buffer in use is drawn in");
                }
                sHolds[o->at] = o->picture;
                sDrawing = o->at;
                sDrawingEnds = sChip + o->cost;
            }
            sChip += o->cost;
        } else if (o->what == FLIP) {
            sLabel[1 * 4] = 0xffffffffu;
            flip(o->at);
            if (sTurned) { /* in the blank itself */
                sTurned = 0;
                show(sChip);
            }
        } else if (o->what == WRITE) {
            sLabel[o->at * 4] = o->value;
        } else if (o->what == STAMP) {
            sStamp[o->at] = sChip;
        }
        sDone++;
    }
}

static void sim_sleep(unsigned us) {
    sNow += us;
    run();
}

static void op(int what, int at, uint32_t value, long cost, int picture) {
    for (; sCtxSim.current > sRing + 16; sCtxSim.current -= 2) { /* the times, which ps3video.c writes itself */
        sOp[sQueuedOps++ % OPS] = (Op){STAMP, sStep, (int)(sCtxSim.current[-1] >> 4 & 255), 0, 0, 0};
    }
    sOp[sQueuedOps++ % OPS] = (Op){what, sStep, at, picture, value, cost};
}

/* ---- the system's and librsx's functions that ps3video.c calls ---- */
void rsxFlushBuffer(gcmContextData *c) { (void)c; run(); sSent = sQueuedOps; }
void gcmSetWaitFlip(gcmContextData *c) { (void)c; op(WAIT, 1, 0, 0, 0); }
s32 gcmSetFlip(gcmContextData *c, const u8 id) { op(FLIP, id, 0, 0, 0); rsxFlushBuffer(c); return 0; }
void rsxSetWriteBackendLabel(gcmContextData *c, u8 i, u32 v) { (void)c; op(WRITE, i, v, 0, 0); }
void rsxSetWriteCommandLabel(gcmContextData *c, u8 i, u32 v) { (void)c; op(WRITE, i, v, 0, 0); }
u32 *gcmGetLabelAddress(const u8 i) { return &sLabel[i * 4]; }
u32 gcmGetFlipStatus(void) { return !sFlipDone; }
void gcmResetFlipStatus(void) { sFlipDone = 0; }
void gcmSetFlipMode(const u32 m) { (void)m; }
s64 gcmGetLastFlipTime(void) { return sFlipAt; }
u64 gcmGetTimeStamp(const u32 i) { return (u64)sStamp[i] * 1000; }
gcmControlRegister *gcmGetControlRegister(void) { return &sControl; }
void rsxSetReferenceCommand(gcmContextData *c, u32 v) { (void)c; sControl.ref = v; }
s32 rsxInit(gcmContextData **c, const u32 a, const u32 b, const void *io) {
    (void)a, (void)b, (void)io;
    sCtxSim.begin = sRing;
    sCtxSim.current = sRing + 16;
    sCtxSim.end = sRing + sizeof(sRing) / 4;
    *c = &sCtxSim;
    return 0;
}
void *rsxMemalign(u32 align, u32 size) { (void)align, (void)size; return sRing + 1024; }
s32 gcmAddressToOffset(const void *a, u32 *o) { (void)a; *o = 64; return 0; }
s32 gcmSetDisplayBuffer(const u8 i, const u32 o, const u32 p, const u32 w, const u32 h) { (void)i, (void)o, (void)p, (void)w, (void)h; return 0; }
void rsxSetWaitForIdle(gcmContextData *c) { (void)c; }
u32 gcmGetReport(const u32 type, const u32 i) { (void)type, (void)i; return 0; } /* (these are of the console's log and of rsx_tile, both off) */
gcmReportData *gcmGetReportDataAddress(const u32 i) { static gcmReportData none; (void)i; return &none; }
void rsxSetZPixelCountEnable(gcmContextData *c, u32 on) { (void)c, (void)on; }
u32 gcmGetTiledPitchSize(const u32 size) { return size; }
s32 gcmSetTileInfo(const u8 i, const u8 l, const u32 o, const u32 s, const u32 p, const u8 c, const u16 b, const u8 k) { (void)i, (void)l, (void)o, (void)s, (void)p, (void)c, (void)b, (void)k; return 0; }
s32 gcmBindTile(const u8 i) { (void)i; return 0; }
s32 gcmUnbindTile(const u8 i) { (void)i; return 0; }
s32 videoConfigure(s32 v, videoConfiguration *c, void *o, s32 b) { (void)v, (void)c, (void)o, (void)b; return 0; }
s32 videoGetState(s32 v, s32 d, videoState *s) {
    (void)v, (void)d;
    memset(s, 0, sizeof(*s));
    s->state = VIDEO_STATE_ENABLED;
    s->displayMode.resolution = VIDEO_RESOLUTION_720;
    return 0;
}
s32 videoGetResolution(s32 id, videoResolution *r) { (void)id; r->width = 1280; r->height = 720; return 0; }
int Port_Setting(const char *name, int def) { (void)name; return def; }
void Port_BootLog(const char *msg) { (void)msg; }
int Port_AspectMilli(void) { return 1778; }
int Port_Widescreen(void) { return 1; }
int atexit(void (*f)(void)) { (void)f; return 0; }

/* ---- the game ---- */
typedef struct { const char *name; int fps60, blanks, jitter, late; long list, chip; int chipJitter; } Case;

static int sTries; /* the times that it began to put pictures between */

static double some(void) { return (double)rand() / RAND_MAX; }

/* steps: of so many blanks, or of either kind by turns (0). list: the PPU's time for one; chip: the RSX's for a picture;
   jitter: how much the first may vary; late: once in so many steps it takes three blanks. */
static void play(const Case *c, int steps, int warm) {
    static long due;
    static int had, played;
    long chip;
    int i, blanks = 2, first = played++ == 0;
    uint32_t off, pitch, w, h;

    for (i = 0; i < steps; i++) {
        int mid;
        if (i == warm) { /* what came before does not count */
            sBlanks = sFresh = sBetweens = sLags = 0;
            sLagSum = sLagMost = 0;
        }
        blanks = c->blanks != 0 ? c->blanks : i % 50 == 0 ? 1 + rand() % 2 : blanks;
        sStep++;
        if (due > sNow) {
            sim_sleep((unsigned)(due - sNow));
        }
        due = due + BLANK * 4L < sNow ? sNow : due;
        due += blanks * BLANK;
        gPortVBlanks += blanks;
        sStepAt[sStep] = sNow;
        chip = c->chip + (long)(some() * c->chipJitter);
        op(DRAW, -1, 0, chip / 2, 0); /* the scene, on its way while the PPU waits for the display */
        sim_sleep((unsigned)(c->list + (long)(some() * c->jitter)) + (c->late && rand() % c->late == 0 ? 3 * BLANK : 0));
        rsxFlushBuffer(sContext);
        if (Port_Ps3VideoBeginRsx(&off, &pitch, &w, &h, NULL) != 0) {
            bad("no buffer");
        }
        for (mid = sDone; mid < sSent; mid++) { /* what this step writes over is the last one's */
            if (sOp[mid % OPS].what == DRAW && sOp[mid % OPS].step < sStep) {
                bad("the last step is not drawn yet");
            }
        }
        op(DRAW, sRsxBack, 0, chip / 2, 2 * sStep);
        if ((c->blanks != 0 || rand() % 8 != 0) && Port_Ps3VideoBetween(&off)) { /* (a cut: nothing to put between) */
            sTries += !had;
            had = 1;
            op(DRAW, sBetween, 0, chip, 2 * sStep - 1);
        } else {
            had = 0;
        }
        Port_Ps3VideoEndRsx();
        if (first && i < 30) { /* the panel turns it on and off as the game goes on, and leaves it as the case has it */
            int on = i < 20 ? (i / 3) & 1 : sSetting;
            if (Port_Ps3VideoFps60(on) != on) {
                bad("fps60 is not as it was asked for");
            }
            sTries = 0; /* (turned on, it tries again at once) */
        }
    }
}

static int sFailed;

static void check(const Case *c, double shown, double lag, int most) {
    double s = (double)sFresh / sBlanks * 59.94, l = (double)sLagSum / sLags / 1000.0;
    int ok = !sBad && s > shown - 0.6 && l < lag + 1.0 && sLagMost < most * 1000L && (c->chip < 18000 || sTries <= 75); /* a quarter of a second, a half, 1, 2, 4, 4... in 213 s */
    printf("%s  %-52s %5.1f pictures a second, %5.1f between; seen after %5.1f ms, %5.1f at most\n", ok ? "ok    " : "FAILED", c->name, s,
           (double)sBetweens / sBlanks * 59.94, l, sLagMost / 1000.0);
    sFailed |= !ok;
}

int main(int argc, char **argv) {
    static const struct { Case c; double shown, lag; int most; } kCases[] = {
        {{"a fight, fps60=0", 0, 2, 0, 0, 7000, 7000}, 30.0, 22.4, 34},
        {{"a fight, fps60=1", 1, 2, 0, 0, 7000, 7000}, 60.0, 46.4, 58},
        {{"a fight, the drawing takes 3 to 10 ms", 1, 2, 7000, 0, 3000, 7000}, 59.9, 48.5, 60},
        {{"a fight, one step in 50 comes three blanks late", 1, 2, 3000, 50, 5000, 7000}, 58.5, 71.0, 110},
        {{"a fight, a picture takes the chip 14 ms", 1, 2, 2000, 0, 5000, 14000}, 30.6, 75.6, 135}, /* 30, if the flips stop it */
        {{"a fight, a picture takes the chip 18 ms", 1, 2, 2000, 0, 5000, 18000}, 30.0, 85.4, 170},
        {{"menus, fps60=0", 0, 1, 0, 0, 5000, 5000}, 59.9, 33.3, 34},
        {{"menus, fps60=1", 1, 1, 0, 0, 5000, 5000}, 59.9, 33.3, 34},
        {{"menus and fights by turns, late ones and cuts", 1, 0, 3000, 40, 4000, 6000}, 55.8, 44.2, 110},
        {{"the console's whole screen, 448 lines", 1, 2, 8000, 0, 14000, 10000, 4000}, 59.9, 81.1, 95},
        {{"the console's split screen, 448 lines", 1, 2, 10000, 0, 16000, 9000, 3000}, 59.8, 72.7, 95},
        {{"the console's whole screen, a heavy moment", 1, 2, 10000, 0, 16000, 13000, 3000}, 59.9, 87.7, 95},
    };
    unsigned n, phase;
    int i = argc > 1 ? atoi(argv[1]) : 0;

    if (i >= (int)(sizeof(kCases) / sizeof(kCases[0]))) {
        return 2;
    }
    srand(1);
    sSetting = kCases[i].c.fps60;
    sStalls = argc > 2 && atoi(argv[2]);
    sBlankAt = BLANK;
    if (Port_Ps3VideoInit() != 0) {
        printf("FAILED  Port_Ps3VideoInit\n");
        return 1;
    }
    { /* the display's blank anywhere in the game's own: the worst of them, and the lag of all */
        long sum = 0, most = 0;
        int lags = 0, blanks = 0, fresh = 0, between = 0;
        for (phase = 0, n = 0; n < 16; n++, phase += BLANK / 16) {
            sBlankAt += BLANK / 16;
            play(&kCases[i].c, 400, 40);
            sum += sLagSum, lags += sLags, blanks += sBlanks, fresh += sFresh, between += sBetweens;
            most = sLagMost > most ? sLagMost : most;
        }
        sLagSum = sum, sLags = lags, sBlanks = blanks, sFresh = fresh, sBetweens = between, sLagMost = most;
    }
    check(&kCases[i].c, kCases[i].shown, kCases[i].lag, kCases[i].most);
    return sFailed;
}
