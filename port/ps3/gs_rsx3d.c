/*
 * The 3D renderer on the RSX (docs/ps3/render3d.md). In a frame it takes, gs_core.c hands every primitive to
 * GsGpu_Draw and gs_vu1.c every batch of a vertex program to GsGpu_DrawVu*, as they do with the PC's gs_draw.c,
 * whose reading of the GS's state is followed here. Differences: what is drawn goes to the RSX at once, in the order
 * it comes; and the picture is made at the PS2's own size, with every pixel sampled where the GS samples it, so that
 * it can be compared with the software rasteriser's, which stays the reference (bt3_settings.txt: rsx3d=0), or at the
 * display's (scene_height=720), as the PC's is at a larger scale.
 *
 * Taken: every frame, of a fight and of the menus, but those with a picture uploaded straight into the display's buffer
 * (a film behind a menu), which only the software shows.
 */
#include <malloc.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <rsx/rsx.h>
#include <sys/systime.h>
#include "gs/gs_internal.h"
#include "gs/gs_2d.h"
#include "gs_interp3d.h"
#include "ps3auto.h"
#include "ps3diag.h"
#include "ps3panel.h"
#include "ps3video.h"
#include "ps3parts.h"
#include "rsx_swizzle.h"
#include "shaders/scene_shaders.h"

#define PIC_W 512
#define PIC_H 448
#define PIC_ROWS 512          /* of the textures it is in: a power of two */
#define PIC_PITCH (PIC_W * 4)
#define BIG_W 1280            /* the most that scene_height makes of it */
#define BIG_H 720
#define BIG_SIZE (BIG_W * 768 * 4) /* its memory: whole tiles, and whole squares of 64 pixels */
#define MID_W 1024            /* and between the two */
#define MID_H 576
#define MID_SIZE (MID_W * MID_H * 4)
#define SCRATCH (512 * 512)   /* texels of the largest texture that is put in the RSX's order */
#define VU_VERTS 131072       /* vertices of the vertex programs, and of the GS, in one frame */
#define GS_VERTS 32768
#define MESH_VERTS 524288     /* and those that stay from picture to picture (gs_vu1.c's meshes) */
#define Z_LEAD 2.0            /* gs_draw.c GS_Z_LEAD */
#define CMD_WORDS (2000u * 1024u / 4u) /* of commands in one frame: ps3video.c starts its 7 MB over with 2 MB left */
#define TEX_SLOTS 1024        /* a power of two */
#define TEX_POOL (64u * 1024u * 1024u)
#define TEX_LEVELS 4          /* of a texture of the stage: it, a half, a quarter and an eighth */

typedef struct { float x, y, z; uint8_t c[4]; float s, t, q; } GsVtx;
typedef struct { float pos[4], nrm[4], st[4]; } VuVtx; /* as in VU memory */

enum { PROG_GS, PROG_SURF, PROG_VU0, PROG_VU4, PROG_VU6, PROGS }; /* (up to PROG_SURF: a GsVtx) */
enum { FP_GS, FP_TABLE, FP_EDGE, FP_SHORT, FP_SOLID, FP_SMOOTH, FPS };

/* What is drawn into: the picture, the PS2's work pages (32 bits a pixel, as wide as high), and copies of the picture:
   one whose alpha has the number of the object at every pixel, the frame a cut fades from, and a large picture at the
   GS's size, which is what the work pages are made of. Then the smoke of a fight at the GS's size (low_takes), and the
   depth it is tested against. The last is the display's buffer: the picture enlarged, and over
   it the HUD, drawn at the display's own size (GsGpu_HudBegins). w, h and rows (of its texture) are GS pixels; tw and th,
   its texture's width and height, texels: more for the picture and its first two copies with scene_height=720. */
enum { AT_PIC, AT_150, AT_170, AT_1F6, AT_1F8, AT_IDS, AT_SNAP, AT_SMALL, AT_LOW, AT_LOWZ, AT_OUT, SURFS };
#define PICTURE PIC_W, PIC_H, PIC_ROWS, PIC_W, PIC_ROWS
static struct { uint16_t fbp, w, h, rows, tw, th; uint32_t off; int ok; } sSurf[SURFS] = {
    {0, PICTURE, 0, 1}, {0x150, 256, 256, 256, 256, 256, 0, 0}, {0x170, 128, 128, 128, 128, 128, 0, 0},
    {0x1F6, 64, 64, 64, 64, 64, 0, 0}, {0x1F8, 64, 64, 64, 64, 64, 0, 0}, {0x1FF, PICTURE, 0, 0},
    {0x1FF, PICTURE, 0, 0}, {0x1FF, PICTURE, 0, 0}, {0x1FF, PICTURE, 0, 0}, {0x1FF, PICTURE, 0, 0}, {0x1FF, PICTURE, 0, 0}};
#define TABLES 32 /* of 256 colours, in one frame */

/* Why something was not drawn. */
enum { SKIP_PASS, SKIP_WORK, SKIP_ROOM, SKIP_LATER, SKIP_ALPHA, SKIPS };
static const char *const kSkip[SKIPS] = {"pass", "work", "room", "later", "alpha"};

/* What the RSX is told for a draw. 32-bit words only: compared as memory. */
typedef struct State {
    uint32_t tex, texdim, texmode; /* offset; width << 16 | height; filtered | swizzled << 1 | (halves of it - 1) << 4 | wrap s << 8 | wrap t << 16 */
    uint32_t blend, blendc;        /* blend_key; FIX as a colour */
    uint32_t zfunc, zwrite, mask;
    uint32_t afunc, aref;
    uint32_t date, bit7;           /* TEST.DATE: 1 + DATM; what is written as the alpha's bit 7: 1 + the bit, 0 not known */
    uint32_t sx, sy, sw, sh;
    float func[4];                 /* scene.cgh texfunc */
    uint32_t at, fp, table;        /* AT_*; FP_*; offset of its second texture, 256 x 1 */
    uint32_t cut;                  /* 1 + the slot of a texture with `cut`, 0: none */
} State;

/* A texture decoded from GS memory: what it was made of, and where it is in the pool (size 0: a free slot). */
typedef struct Tex {
    uint64_t tex0, texa;
    uint32_t gen, at, size, dim;
    uint32_t swizzled;
    uint32_t levels; /* it, and halves of it after it */
    uint32_t key;  /* the alpha of its whole palette if that is one of GfxAlphaKey's, 0xF4..0xFE */
    unsigned last; /* the frame that last used it */
    int trimmed;
    float cut[8];  /* a puff of smoke, with nothing round it: the least and the most x, y, x + y and x - y, in texels, that see any of it */
} Tex;

static gcmContextData *sCtx;
int gsScale = 1; /* gs_core.c: the picture is as large as the PS2's */
static int sReady, sOn, sPass, sFresh; /* set up; this frame is ours; the picture is bound; it has to be cleared */
static uint32_t *sPic, *sDepth;
static uint32_t sDepthOff, sWhiteOff, sTableOff;
static uint32_t sSizeOff[3][4]; /* the picture, its two copies and its depth: at the GS's size, MID and BIG (0: there is none) */
uint32_t gRsx3dSteps[3];        /* drawn at each (ps3diag.c) */
int gRsx3dHeight;               /* scene_height, in lines (0: Auto_Step's); ps3panel.c changes it, and ps3diag.c with test_scene_ab */
uint32_t gRsx3dSize[2] = {PIC_W, PIC_H}; /* what came of it: the picture's width and height */
int gRsxOptions, gRsxRefused;
static int sOptions;            /* RSX_* in force */
static uint32_t sTiled;         /* the widths of the display and the picture when the tiles were bound */
static uint32_t *sScratch;
static int sStage;              /* the texture asked for is the stage's, which is seen from afar */
static uint32_t sNoDepthOff;    /* for the surfaces without depth: neither read nor written, but not in the picture's tiles */
static int sFade;               /* AT_SNAP was made or used in this frame */
static int sKeyed;              /* a fighter the camera is too near to was drawn as a key (state_make) in this frame */
static uint32_t *sTable;
static uint32_t sTables; /* used in this frame */
static uint32_t sEdge;   /* the table of the outline that is due, 0: none */
static int sFog;         /* the byte the depth page's tables are read by: from the depth, or the object's number */
static uint32_t sAt;     /* the surface that is bound */
typedef struct { uint32_t what, colour, depth; int x0, y0, x1, y1; } Clear; /* what: GCM_CLEAR_*, 0 for none */
static int sAlphaLeft;   /* in this picture something without any alpha was left out (gpu_draw), so its alpha is not the GS's there */
static uint32_t sAlphaWanted; /* until that picture nothing is */
static Clear sClear;     /* the last thing that was drawn, still to be sent (flat) */
/* A fight clears the alpha or its bit 7 (the stencil) of the whole picture up to six times in a frame, and of the display's
   buffer three, mostly to what they are or to be written over whole with nobody having looked. What is known of them now,
   -1: nothing; and, while nothing has read it, where in the ring the last clear has its mask, to take it back out of there. */
static int sAlphaAll, sBitAll;
static u32 *sAlphaIdle, *sBitIdle;
static float sCover;     /* strips of the picture's height have been drawn from its left side to here, */
static uint32_t sCoverMask, sCoverBit; /* all with these */
static int sCovered;            /* the last of them was the draw at hand */
/* The numbers of the objects: the picture's own alpha while nothing else is written there, and only then a copy of it. */
enum { IDS_COPY, IDS_LIVE, IDS_SPENT };
static int sIds;
static int sIdsOwe;             /* a tint without any colour was left out: that alpha is to be 0 */
static uint32_t sTableData[2][256], sTableIs[2], sTableTurn; /* the last two tables, as the PPU can read them */
static u32 *sTableAt, *sTableWas; /* where in the ring the last one is bound, and the one before */
static uint32_t sOnlyAlpha;     /* clears sent of nothing else, which tables_join may pass over */
static float sNearZ;            /* the alpha is 0 where the depth is above this; 0: not known */
/* The smoke of a fight, which is over the whole of a large picture ten times: at the GS's size, over nothing, with what is
   left to see behind it as its alpha; low_end lays that over the picture. */
static int sLow, sLowOn, sLows;  /* it is being drawn; this picture has it; how often it was begun in it */
static int sLate;                /* the objects' numbers were used: the rest of the scene is mostly smoke */
static float sLowArea;           /* what there was of it, in GS pixels */
static struct { uint16_t x, y, w, h; float at[4]; } sLowBox[2]; /* scissors in the picture, and what of them was drawn into: left, top, right, bottom */
static int sSection = -1; /* SEC_*, -1: the frame has not begun */
static uint32_t sOut[6]; /* AT_OUT's width and height, and in it the picture's x, y, width and height */
static uint32_t sOutDepthOff;
static int sHud;         /* the HUD has begun: what goes to the picture goes to AT_OUT */
static VuVtx *sVuVerts;
static GsVtx *sGsVerts;
static uint32_t sVuOff, sGsOff, sVuUsed, sGsUsed, sMeshUsed; /* (the meshes come after the two halves) */
static unsigned sHalf; /* of the vertex memory: one frame writes a half while the RSX reads the other */
static float sBias;    /* scene.cgh offset.z, in depth steps */

static const void *const kProg[PROGS] = {gs_vpo, surf_vpo, vu0_vpo, vu4_vpo, vu6_vpo};
static void *sProgCode[PROGS];
static const void *const kFp[FPS] = {gs_fpo, table_fpo, edge_fpo, short_fpo, solid_fpo, smooth_fpo};
static uint32_t sFpOff[FPS], sFpNow; /* the one that is loaded */
static const uint32_t *sWhite;
static const uint8_t *sFpCode;

static int sProg;       /* what the RSX has now; -1: unknown */
static State sNow;
static int sHaveNow;
static float sConst[32][4];
static uint32_t sConstKnown;
static uint32_t sRunFirst, sRunCount, sRunType; /* vertices of the GS that go in one draw */

static Tex sTex[TEX_SLOTS];
static uint8_t *sPool;
static uint32_t sPoolOff, sPoolAt;
static int sTexNew;      /* texels were written since the RSX's texture cache was last emptied */
static unsigned sFrames; /* pictures shown: one's memory is free again two later */
static uint32_t sStateGen = 1; /* what state_get remembers holds no longer: a new frame, a page drawn in, the HUD, an outline */
static uint32_t sDrawn[512]; /* page + 1's upload count when something was last drawn there: a picture, not a texture */

static u32 *sCmdStart; /* the ring where ps3video.c last looked for the room of CMD_WORDS */
static unsigned sStatNew, sStatTexels, sStatEvicted;
static unsigned sStatDraws[PROGS], sStatSkip[SKIPS], sStatVerts, sStatCmd, sStatFrames;

/* fps60: after a step's picture the RSX is called to a copy of its commands, with the constants of gs_interp3d.c and
   into another of the display's buffers: the picture between that step and the last one. The commands are in two
   stretches, the scene and what goes over it; those of the display's queue, between the two, must not come twice. */
static uint32_t *sCopy; /* NULL: fps60 is off */
static uint32_t *sCopyRoom; /* NULL: it cannot be on */
static InterpMemory *sInterp;
static uint32_t sCopyOff;
static u32 *sStretch[2][2];      /* where each begins and ends */
static u32 *sOutAt[4];           /* in the second, the offset of the display's buffer, each time it is made the target */
static uint32_t sOuts;
static uint64_t sPicOffset;      /* the scene's XYOFFSET */
static uint32_t sLastOut;        /* the display's buffer with the last step's picture */

extern int gGsMainFbp;  /* gs_sony.c: the frame buffer the game shows */
#define GS_PRIM_SURFACE 0x800 /* a bit of PRIM the GS does not have: the stage's water or lava (src/battle/eft_c.c, eft_d.c) */
int gRsx3dPair; /* 1: the software draws the coming list; 2: the same list again, on the RSX */
extern int Port_Setting(const char *name, int def);
extern int Port_PageAspectMilli(void); /* plat_stub.c: the shape of the page shown now */
extern void Port_Ps3VideoTimes(uint64_t *waitNs, uint64_t *rsxNs, uint32_t *pictures); /* ps3video.c */
extern int Port_FxOff(int bit);         /* ps3panel.c */

static uint32_t lines(uint32_t at);

static int whole(const Clear *c) {
    uint32_t at = sAt == AT_OUT;
    return (at || sAt == AT_PIC) && c->x0 <= (int)(at ? sOut[2] : 0) && c->y0 <= (int)(at ? sOut[3] : 0) &&
           c->x1 >= (int)(at ? sOut[2] + sOut[4] : sSurf[AT_PIC].tw) && c->y1 >= (int)(at ? sOut[3] + sOut[5] : lines(AT_PIC));
}

static void known(int alpha, int bit) {
    sAlphaAll = alpha;
    sBitAll = bit;
    sAlphaIdle = sBitIdle = NULL;
    sCover = 0.0f;
}

/* The display's buffer has no depth that counts, and to clear the whole word is faster than a part of it. */
static uint32_t clear_mask(uint32_t what) {
    return sAt != AT_OUT ? what : (what & GCM_CLEAR_S) ? what | GCM_CLEAR_Z : what & ~GCM_CLEAR_Z;
}

static void take_back(u32 **idle, uint32_t bit) {
    if (*idle != NULL) {
        **idle = clear_mask(**idle & ~bit);
        if (**idle == 0) {
            (*idle)[-1] = 1u << 18 | 0x100u; /* NV4097_NO_OPERATION, one argument: nobody says what a clear of nothing does */
        }
    }
    *idle = NULL;
}

/* sClear in a picture whose clears are followed: less of it, if some is as it would leave it. */
static void clear_known(void) {
    int all = whole(&sClear), alpha = (int)(sClear.colour >> 24), bit = (int)(sClear.depth & 1);

    if (sClear.what & GCM_CLEAR_A) {
        if (sAlphaAll == alpha && !(sClear.what & GCM_CLEAR_R)) {
            sClear.what &= ~GCM_CLEAR_A;
        } else if (all) {
            take_back(&sAlphaIdle, GCM_CLEAR_A);
        }
        sAlphaAll = all || sAlphaAll == alpha ? alpha : -1;
        sAlphaLeft &= !all;
    }
    if (sClear.what & GCM_CLEAR_S) {
        if (sBitAll == bit && !(sClear.what & GCM_CLEAR_Z)) {
            sClear.what &= ~GCM_CLEAR_S;
        } else if (all) {
            take_back(&sBitIdle, GCM_CLEAR_S);
        }
        sBitAll = all || sBitAll == bit ? bit : -1;
    }
    sClear.what = clear_mask(sClear.what);
    sCover = 0.0f;
}

/* Where in the ring the clear just sent has its mask. */
static u32 *clear_send(uint32_t what) {
    u32 *at = sCtx->current;

    rsxClearSurface(sCtx, what);
    while (at < sCtx->current && *at != what) {
        at++;
    }
    return at < sCtx->current ? at : NULL;
}

static void run_flush(void) {
    int follow = (sOptions & RSX_CLEAR) && (sAt == AT_PIC || sAt == AT_OUT);

    if (sClear.what != 0 && follow) {
        clear_known();
    }
    if (sClear.what != 0) { /* flat: nothing has been drawn since */
        u32 *at;

        sNearZ = sAt == AT_PIC ? 0.0f : sNearZ;
        rsxSetScissor(sCtx, (u16)sClear.x0, (u16)sClear.y0, (u16)(sClear.x1 - sClear.x0), (u16)(sClear.y1 - sClear.y0));
        rsxSetColorMask(sCtx, GCM_COLOR_MASK_R | GCM_COLOR_MASK_G | GCM_COLOR_MASK_B | GCM_COLOR_MASK_A);
        rsxSetDepthWriteEnable(sCtx, GCM_TRUE);
        rsxSetStencilMask(sCtx, 1);
        rsxSetClearColor(sCtx, sClear.colour);
        rsxSetClearDepthStencil(sCtx, sClear.depth);
        at = clear_send(sClear.what);
        if (follow && at != NULL && whole(&sClear) && !(sClear.what & GCM_CLEAR_R) && (sAt == AT_OUT || !(sClear.what & GCM_CLEAR_Z))) {
            sAlphaIdle = (sClear.what & GCM_CLEAR_A) ? at : sAlphaIdle;
            sBitIdle = (sClear.what & GCM_CLEAR_S) ? at : sBitIdle;
        }
        gListCount[COUNT_DRAWS]++;
        sOnlyAlpha += (sClear.what & ~(uint32_t)(GCM_CLEAR_A | GCM_CLEAR_S)) == 0;
        sClear.what = 0;
        sHaveNow = 0;
    }
    if (sRunCount != 0) {
        rsxDrawVertexArray(sCtx, sRunType, sRunFirst, sRunCount);
        sStatDraws[PROG_GS]++;
        gListCount[COUNT_DRAWS]++;
        sRunCount = 0;
    }
}

static void between_draw(int kind, int ctx, const State *s, uint32_t name, const float *corner);

/* (Read as they are: -mstrict-align turns a memcpy of 8 of a float's bytes into 8 loads, 8 stores and a wait for them.) */
static int differ(const float *a, const float *b, uint32_t vectors) {
    typedef uint64_t Pair __attribute__((may_alias));
    const Pair *x = (const Pair *)(const void *)a, *y = (const Pair *)(const void *)b;
    uint64_t d = 0;
    uint32_t i;

    for (i = 0; i < vectors * 2; i++) {
        d |= x[i] ^ y[i];
    }
    return d != 0;
}

/* Vertex constants, eight at a time: as many as one command takes. */
static void set_consts(uint32_t base, uint32_t count, const float *v) {
    uint32_t i, n;
    int part = ListPart(PART_CONSTS);

    for (i = 0; i < count; i += n) {
        uint32_t bits;

        n = count - i < 8 ? count - i : 8;
        bits = ((1u << n) - 1) << (base + i);
        if ((sConstKnown & bits) != bits || differ(sConst[base + i], v + i * 4, n)) {
            memcpy(sConst[base + i], v + i * 4, n * 16);
            sConstKnown |= bits;
            if (sCopy != NULL && base + i < INTERP_GROUPS * 8) { /* after the command's first word and `base` */
                Interp_Load((int)(base + i) / 8, sCtx->current + 2);
            }
            rsxLoadVertexProgramParameterBlock(sCtx, base + i, n, sConst[base + i]);
        }
    }
    ListPart(part);
}

static void set_prog(int prog) {
    if (sProg == prog) {
        return;
    }
    if (sProg < 0 || (sProg <= PROG_SURF) != (prog <= PROG_SURF)) {
        if (prog <= PROG_SURF) {
            uint32_t at = sGsOff + sHalf * GS_VERTS * (uint32_t)sizeof(GsVtx);
            rsxBindVertexArrayAttrib(sCtx, GCM_VERTEX_ATTRIB_POS, 0, at, sizeof(GsVtx), 3, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
            rsxBindVertexArrayAttrib(sCtx, GCM_VERTEX_ATTRIB_COLOR0, 0, at + offsetof(GsVtx, c), sizeof(GsVtx), 4, GCM_VERTEX_DATA_TYPE_U8, GCM_LOCATION_RSX);
            rsxBindVertexArrayAttrib(sCtx, GCM_VERTEX_ATTRIB_TEX0, 0, at + offsetof(GsVtx, s), sizeof(GsVtx), 3, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        } else {
            uint32_t at = sVuOff;
            rsxBindVertexArrayAttrib(sCtx, GCM_VERTEX_ATTRIB_POS, 0, at, sizeof(VuVtx), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
            rsxBindVertexArrayAttrib(sCtx, GCM_VERTEX_ATTRIB_NORMAL, 0, at + offsetof(VuVtx, nrm), sizeof(VuVtx), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
            rsxBindVertexArrayAttrib(sCtx, GCM_VERTEX_ATTRIB_TEX0, 0, at + offsetof(VuVtx, st), sizeof(VuVtx), 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        }
    }
    rsxLoadVertexProgram(sCtx, (const rsxVertexProgram *)kProg[prog], sProgCode[prog]);
    sProg = prog;
}

static void section_end(void) {
    static uint32_t before;
    if (sSection >= 0) {
        gRsxSecDraws[sSection] += gListCount[COUNT_DRAWS] - before;
    }
    before = gListCount[COUNT_DRAWS];
    sSection = -1;
}

/* What the commands from here on are for (the console test's log). */
static void section(int id) {
    if (id != sSection) {
        run_flush();
        section_end();
        sSection = id;
        Port_Ps3VideoSection(id);
    }
}

/* The section of the GS's own primitives. */
static int section_of(const State *s) {
    return s->at == AT_OUT ? SEC_HUD : s->at != AT_PIC && s->at != AT_LOW ? SEC_PAGES : s->fp == FP_EDGE ? SEC_EDGE : s->fp == FP_TABLE ? SEC_FOG : SEC_EFFECTS;
}

/* The lines of a surface that are drawn. */
static uint32_t lines(uint32_t at) {
    return (uint32_t)sSurf[at].th * sSurf[at].h / sSurf[at].rows;
}

/* Whether a surface has more pixels than the GS's: nothing is moved in it (pass_begin). */
static int large(uint32_t at) {
    return at == AT_OUT || sSurf[at].tw != sSurf[at].w;
}

/* Makes a surface the target and puts every state that apply() does not follow in place. A pixel of the GS is sampled
   at its corner, one of the RSX in its middle: at the GS's own size everything is moved by half a pixel, less a
   sixteenth so that an edge that falls on a pixel is on its near side. */
static void pass_begin(uint32_t at) {
    int out = at == AT_OUT, deep = out || at == AT_PIC || at == AT_LOW, i;
    uint32_t w = out ? sOut[0] : sSurf[at].tw, h = out ? sOut[1] : sSurf[at].th;
    f32 vw = (f32)(out ? sOut[4] : w), vh = (f32)(out ? sOut[5] : lines(at)), move = large(at) ? 0.0f : 7.0f / 16.0f;
    f32 scale[4] = {vw * 0.5f, vh * -0.5f, 1.0f, 0.0f};
    f32 offset[4] = {(out ? (f32)sOut[2] : move) + vw * 0.5f, (out ? (f32)sOut[3] : move) + vh * 0.5f, 0.0f, 0.0f};
    gcmSurface sf;

    memset(&sf, 0, sizeof(sf));
    sf.colorFormat = GCM_SURFACE_A8R8G8B8;
    sf.colorTarget = GCM_SURFACE_TARGET_0;
    for (i = 0; i < 4; i++) {
        sf.colorLocation[i] = GCM_LOCATION_RSX;
        sf.colorPitch[i] = 64;
    }
    sf.colorOffset[0] = sSurf[at].off;
    sf.colorPitch[0] = w * 4;
    sf.depthFormat = deep ? GCM_SURFACE_ZETA_Z24S8 : GCM_SURFACE_ZETA_Z16;
    sf.depthLocation = GCM_LOCATION_RSX;
    sf.depthOffset = out ? sOutDepthOff : at == AT_LOW ? sSizeOff[0][3] : deep ? sDepthOff : sNoDepthOff; /* only the picture's is tested and written; AT_OUT uses the stencil */
    sf.depthPitch = deep ? w * 4 : (w * 2 + 63) & ~63u;
    sf.type = GCM_SURFACE_TYPE_LINEAR;
    sf.antiAlias = GCM_SURFACE_CENTER_1;
    sf.width = (u16)w;
    sf.height = (u16)h;
    if (out) {
        sOutAt[sOuts++ & 3] = sCtx->current + 12; /* the word where rsxSetSurface puts colorOffset[0] */
    }
    rsxSetSurface(sCtx, &sf);
    rsxSetViewport(sCtx, 0, 0, (u16)w, (u16)(out ? h : lines(at)), 0.0f, 1.0f, scale, offset);
    rsxSetZMinMaxControl(sCtx, GCM_FALSE, GCM_TRUE, GCM_FALSE); /* the GS has no near or far plane */
    rsxSetColorMaskMrt(sCtx, 0);
    rsxSetShadeModel(sCtx, GCM_SHADE_MODEL_SMOOTH);
    rsxSetCullFaceEnable(sCtx, GCM_FALSE);
    rsxSetDepthTestEnable(sCtx, at == AT_PIC || at == AT_LOW ? GCM_TRUE : GCM_FALSE);
    rsxSetStencilTestEnable(sCtx, GCM_FALSE);
    rsxSetUserClipPlaneControl(sCtx, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE,
                               GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE,
                               GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE);
    rsxLoadFragmentProgramLocation(sCtx, (const rsxFragmentProgram *)gs_fpo, sFpOff[FP_GS], GCM_LOCATION_RSX);
    rsxInvalidateVertexCache(sCtx);
    rsxInvalidateTextureCache(sCtx, GCM_INVALIDATE_TEXTURE);
    sFpNow = FP_GS;
    sProg = -1;
    sHaveNow = 0;
    sConstKnown = 0;
}

/* The picture as the target, at the first draw after a present (the frame's clear comes before its list). */
static void pass_picture(void) {
    if (sPass) {
        return;
    }
    sPass = 1;
    sAlphaLeft = 0;
    sIds = IDS_COPY;
    sIdsOwe = 0;
    sTableAt = sTableWas = NULL;
    sNearZ = 0.0f;
    sAt = AT_PIC;
    if (sFresh || sCmdStart > sCtx->current) { /* the software's frames, or the ring started over in between */
        sCmdStart = sCtx->current;
    }
    if (sCopy != NULL) {
        static unsigned began;
        Interp_Begin(!sFresh && gGsFrame - began == 1); /* (a step whose picture was left out counts) */
        began = gGsFrame;
        sStretch[0][0] = sCtx->current;
    }
    /* a picture's worth of smoke is dearer than all there is to do for the small one, from here on */
    sLowOn = (sOptions & RSX_LOW) && large(AT_PIC) && sLowArea > (sSurf[AT_PIC].tw == BIG_W ? 3.0f : 4.0f) * (sLowOn ? 0.7f : 1.0f) * PIC_W * PIC_H;
    sLowArea = 0.0f;
    sLow = sLows = sLate = 0;
    pass_begin(AT_PIC);
    if (sFresh) { /* the software drew the frame before */
        sFresh = 0;
        rsxSetScissor(sCtx, 0, 0, sSurf[AT_PIC].tw, sSurf[AT_PIC].th);
        rsxSetColorMask(sCtx, GCM_COLOR_MASK_R | GCM_COLOR_MASK_G | GCM_COLOR_MASK_B | GCM_COLOR_MASK_A);
        rsxSetClearColor(sCtx, 0);
        rsxSetClearDepthStencil(sCtx, 0);
        rsxClearSurface(sCtx, GCM_CLEAR_M);
        known(0, 0);
    } else { /* a bit set_stencil's shortcut left on would keep the sky from being drawn, frame after frame */
        rsxSetScissor(sCtx, 0, 0, sSurf[AT_PIC].tw, sSurf[AT_PIC].th);
        rsxSetStencilMask(sCtx, 1);
        rsxSetClearDepthStencil(sCtx, 0);
        known(-1, 0);
        sBitIdle = clear_send(GCM_CLEAR_S);
    }
}

/* `s` is about to be drawn: does it read the picture's alpha? shortcut: this picture has it wrong where something was left out, and
   only those that follow have it right; draw all of them again if a scene ever shows it (the log counts them). */
static void alpha_read(const State *s) {
    if (sAlphaLeft && (s->tex == sSurf[AT_PIC].off || ((s->at == AT_PIC || s->at == AT_OUT) && (s->blend >> 7 & 3) == 1))) {
        sAlphaLeft = 0;
        sAlphaWanted = sStatFrames + 300;
        sStatSkip[SKIP_ALPHA]++;
    }
}

/* What a draw that is not left out reads and writes of what clear_known follows. v: of a rectangle. */
static void followed(const State *s, const GsVertex *v) {
    int out = s->at == AT_OUT;

    sCovered = 0;
    if (sClear.what != 0) {
        run_flush();
    }
    if (s->tex == sSurf[AT_PIC].off || (s->blend >> 7 & 3) == 1) {
        sAlphaIdle = NULL;
    }
    if (!out && s->at != AT_PIC) {
        return;
    }
    if ((s->mask & GCM_COLOR_MASK_A) || s->zwrite) {
        sNearZ = 0.0f;
    }
    sBitIdle = s->date != 0 ? NULL : sBitIdle;
    sAlphaAll = (s->mask & GCM_COLOR_MASK_A) ? -1 : sAlphaAll;
    sBitAll = s->bit7 != 0 && s->bit7 != s->date ? -1 : sBitAll;
    /* one of the strips that the game lays side by side over the whole picture? With the last one all of it is written */
    if (v == NULL || s->afunc != GCM_ALWAYS || s->date != 0 || (!out && s->zfunc != GCM_ALWAYS) || v[0].y > 0.0f || v[1].y < PIC_H ||
        s->sx > (out ? sOut[2] : 0) || s->sy > (out ? sOut[3] : 0) || s->sw < (out ? sOut[4] : sSurf[AT_PIC].tw) || s->sh < (out ? sOut[5] : lines(AT_PIC)) ||
        (v[0].x > 0.0f && (v[0].x != sCover || s->mask != sCoverMask || s->bit7 != sCoverBit))) {
        sCover = 0.0f;
        return;
    }
    sCover = v[1].x;
    sCoverMask = s->mask;
    sCoverBit = s->bit7;
    if (sCover >= PIC_W) {
        if (s->mask & GCM_COLOR_MASK_A) {
            take_back(&sAlphaIdle, GCM_CLEAR_A);
            sAlphaLeft = 0;
        }
        if (s->bit7 != 0) {
            take_back(&sBitIdle, GCM_CLEAR_S);
            sBitAll = (int)s->bit7 - 1;
        }
        sCover = 0.0f;
        sCovered = 1;
    }
}

/* The alpha's bit 7 of all of the target as a draw would find it; -1: not known. */
static int bit_now(void) {
    int bit = (int)(sClear.depth & 1);

    return !(sClear.what & GCM_CLEAR_S) ? sBitAll : sBitAll == bit || whole(&sClear) ? bit : -1;
}

static void low_end(void);
static uint32_t edge(uint32_t at, int axis, uint32_t v);
static int bit_now(void);

/* Another surface as the target, once what was drawn into the last one can be read. */
static void surface(uint32_t at) {
    pass_picture();
    if (sLow && at != AT_LOW) {
        low_end();
    }
    if (at == AT_PIC) {
        sSurf[AT_SMALL].ok = 0;
    }
    if (sAt != at) {
        run_flush();
        rsxSetWaitForIdle(sCtx);
        pass_begin(at);
        sAt = at;
    }
}

/* gs_draw.c blend_key: ((A - B) * C >> 7) + D as factors of source and destination, 0 nothing, 1 one, 2 C, 3 -C,
   4 1 - C, 5 1 + C (one is all there is). Bit 9: the program scales the source by its alpha, above 0x80 too. */
static uint32_t blend_key(uint64_t alpha, int abe) {
    int A = alpha & 3, B = (alpha >> 2) & 3, C = (alpha >> 4) & 3, D = (alpha >> 6) & 3, k[2], i;

    if (!abe) {
        return 0;
    }
    for (i = 0; i < 2; i++) {
        int c = (A == i) - (B == i), one = D == i;
        k[i] = c == 0 ? one : c > 0 ? (one ? 5 : 2) : (one ? 4 : 3);
    }
    return 1u | (uint32_t)k[0] << 1 | (uint32_t)k[1] << 4 | (uint32_t)C << 7 |
           (uint32_t)(C == 0 && (k[0] == 2 || k[0] == 3) && k[1] <= 1) << 9;
}

static void set_blend(uint32_t key, uint32_t c) {
    uint32_t k0 = (key >> 1) & 7, k1 = (key >> 4) & 7, C = (key >> 7) & 3, i;
    u16 fc = C == 0 ? GCM_SRC_ALPHA : C == 1 ? GCM_DST_ALPHA : GCM_CONSTANT_ALPHA;
    u16 fi = C == 0 ? GCM_ONE_MINUS_SRC_ALPHA : C == 1 ? GCM_ONE_MINUS_DST_ALPHA : GCM_ONE_MINUS_CONSTANT_ALPHA;
    u16 f[2];

    key = (sOptions & RSX_NO_BLEND) ? 0 : key;
    rsxSetBlendEnable(sCtx, key & 1);
    if (!(key & 1)) {
        return;
    }
    for (i = 0; i < 2; i++) {
        uint32_t k = i ? k1 : k0;
        f[i] = k == 0 ? GCM_ZERO : k == 1 || k == 5 ? GCM_ONE : k == 4 ? fi : fc;
    }
    if (key & (1u << 9)) {
        f[0] = GCM_ONE;
    }
    rsxSetBlendFunc(sCtx, f[0], f[1], sAt == AT_LOW ? GCM_ZERO : GCM_ONE, sAt != AT_LOW ? GCM_ZERO : k1 == 4 ? GCM_ONE_MINUS_SRC_ALPHA : GCM_ONE);
    rsxSetBlendEquation(sCtx, k0 == 3 ? GCM_FUNC_REVERSE_SUBTRACT : k1 == 3 ? GCM_FUNC_SUBTRACT : GCM_FUNC_ADD, GCM_FUNC_ADD);
    rsxSetBlendColor(sCtx, c, 0);
}

/* Bit 7 of the picture's alpha, which TEST.DATE asks for, is kept in the stencil buffer: in the picture 0x80 is
   already the most there is. shortcut: one bit for a whole draw, so a texture's alpha leaves it as it was; a second
   colour target like the PC's if a scene shows the difference. */
static void set_stencil(uint32_t date, uint32_t bit7) {
    rsxSetStencilTestEnable(sCtx, date != 0 || bit7 != 0);
    if (date != 0 || bit7 != 0) {
        uint32_t op = bit7 == 0 || bit7 == date ? GCM_KEEP : date != 0 ? GCM_INVERT : GCM_REPLACE;
        rsxSetStencilFunc(sCtx, date != 0 ? GCM_EQUAL : GCM_ALWAYS, (date != 0 ? date : bit7) - 1, 1);
        rsxSetStencilOp(sCtx, GCM_KEEP, GCM_KEEP, op);
        rsxSetStencilMask(sCtx, 1);
    }
}

static void apply(const State *s) {
    int all = !sHaveNow;
    uint32_t fp;

    if (!all && memcmp(s, &sNow, sizeof(*s)) == 0) {
        return;
    }
    fp = s->fp;
    if ((sOptions & RSX_SHORT) && fp == FP_GS && s->func[3] == 0.0f && !(s->blend >> 9 & 1)) { /* what most need of it */
        fp = s->func[2] == 0.0f ? FP_SHORT : s->func[0] == 0.0f && s->func[1] == 0.0f && s->func[2] == 1.0f ? FP_SOLID : FP_GS;
    }
    if (fp != sFpNow) {
        rsxLoadFragmentProgramLocation(sCtx, (const rsxFragmentProgram *)kFp[fp], sFpOff[fp], GCM_LOCATION_RSX);
        sFpNow = fp;
    }
    if (s->table != 0 && (all || s->table != sNow.table || s->tex != sNow.tex)) {
        gcmTexture t;
        rsxSetWaitForIdle(sCtx); /* the depth may be the bound target's */
        sTexNew = 1;
        Rsx_TextureDesc(&t, s->table, 256, 1, GCM_TEXTURE_FORMAT_A8R8G8B8);
        sTableWas = sTableAt;
        sTableAt = sCtx->current;
        rsxLoadTexture(sCtx, 1, &t);
        while (sTableAt < sCtx->current && *sTableAt != s->table) {
            sTableAt++;
        }
        rsxTextureControl(sCtx, 1, GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
        rsxTextureFilter(sCtx, 1, 0, GCM_TEXTURE_NEAREST, GCM_TEXTURE_NEAREST, GCM_TEXTURE_CONVOLUTION_QUINCUNX);
        rsxTextureWrapMode(sCtx, 1, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE, 0, GCM_TEXTURE_ZFUNC_LESS, 0);
    }
    if (all || sTexNew || s->tex != sNow.tex || s->texdim != sNow.texdim) {
        gcmTexture t;
        if (sTexNew) {
            rsxInvalidateTextureCache(sCtx, GCM_INVALIDATE_TEXTURE);
            sTexNew = 0;
        }
        Rsx_TextureDesc(&t, s->tex, (uint16_t)(s->texdim >> 16), (uint16_t)s->texdim, GCM_TEXTURE_FORMAT_A8R8G8B8);
        if ((sOptions & RSX_NO_TEXTURE) && s->fp == FP_GS) {
            Rsx_TextureDesc(&t, sWhiteOff, 1, 1, GCM_TEXTURE_FORMAT_A8R8G8B8);
        } else if (s->texmode & 2) {
            t.format = GCM_TEXTURE_FORMAT_A8R8G8B8;
            t.pitch = 0;
            t.mipmap = 1 + (s->texmode >> 4 & 15);
        }
        rsxLoadTexture(sCtx, 0, &t);
        rsxTextureControl(sCtx, 0, GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
    }
    if (all || s->texmode != sNow.texmode) {
        u8 f = (s->texmode & 1) ? GCM_TEXTURE_LINEAR : GCM_TEXTURE_NEAREST;
        int halves = (s->texmode & 0xF0) != 0; /* half a level nearer than the RSX would choose: they are not to be seen */
        rsxTextureFilter(sCtx, 0, halves ? -128 & 0x1FFF : 0, halves ? f == GCM_TEXTURE_LINEAR ? GCM_TEXTURE_LINEAR_MIPMAP_LINEAR : GCM_TEXTURE_NEAREST_MIPMAP_NEAREST : f, f, GCM_TEXTURE_CONVOLUTION_QUINCUNX);
        rsxTextureWrapMode(sCtx, 0, (u8)(s->texmode >> 8), (u8)(s->texmode >> 16), GCM_TEXTURE_CLAMP_TO_EDGE, 0, GCM_TEXTURE_ZFUNC_LESS, 0);
    }
    if (all || s->blend != sNow.blend || s->blendc != sNow.blendc) {
        set_blend(s->blend, s->blendc);
    }
    if (all || s->zfunc != sNow.zfunc) { rsxSetDepthFunc(sCtx, s->zfunc); }
    if (all || s->zwrite != sNow.zwrite) { rsxSetDepthWriteEnable(sCtx, s->zwrite); }
    if (all || s->mask != sNow.mask) { rsxSetColorMask(sCtx, s->mask); }
    if (all || s->afunc != sNow.afunc || s->aref != sNow.aref) {
        rsxSetAlphaTestEnable(sCtx, s->afunc != GCM_ALWAYS);
        rsxSetAlphaFunc(sCtx, s->afunc, s->aref);
    }
    if (all || s->date != sNow.date || s->bit7 != sNow.bit7) { set_stencil(s->date, s->bit7); }
    if (all || s->sx != sNow.sx || s->sy != sNow.sy || s->sw != sNow.sw || s->sh != sNow.sh) {
        rsxSetScissor(sCtx, (u16)s->sx, (u16)s->sy, (sOptions & RSX_ONE_PIXEL) ? 1 : (u16)s->sw, (sOptions & RSX_ONE_PIXEL) ? 1 : (u16)s->sh);
    }
    sNow = *s;
    sHaveNow = 1;
}

/* gs_draw.c clut_hash: the content of a palette, remembered until its pages are written again. */
static uint32_t clut_hash(uint32_t cbp, uint32_t cpsm, uint32_t count) {
    static struct { uint32_t key, gen0, gen1, hash; } memo[1024];
    uint32_t key = cbp << 5 | cpsm << 1 | (count == 256), slot = (key * 2654435761u) >> 22, h = 2166136261u, i;
    uint32_t g0 = gGsPageGen[(cbp / 32) & 511], g1 = gGsPageGen[(cbp / 32 + 1) & 511];

    if (memo[slot].key == key + 1 && memo[slot].gen0 == g0 && memo[slot].gen1 == g1) {
        return memo[slot].hash;
    }
    if (count == 256 && cpsm == 0) { /* 16 x 16 words: four blocks */
        h = Gs_BlocksHash(cbp, 4);
    } else {
        for (i = 0; i < count; i++) {
            h = (h ^ (count == 256 ? Gs_VramRead(cbp, 1, cpsm, i & 15, i >> 4) : Gs_VramRead(cbp, 1, cpsm, i & 7, i >> 3))) * 16777619u;
        }
    }
    memo[slot].key = key + 1;
    memo[slot].gen0 = g0;
    memo[slot].gen1 = g1;
    memo[slot].hash = h;
    return h;
}

/* A slot with `size` bytes of the pool. The pool is filled round and round; what the RSX may still be reading is
   passed over. NULL: all of it is in use. */
static Tex *tex_alloc(uint32_t size) {
    int i, turns = 0, slot = -1;

    while (turns < 2) {
        const Tex *busy = NULL;

        if (sPoolAt + size > TEX_POOL) {
            sPoolAt = 0;
            turns++;
        }
        for (i = 0; i < TEX_SLOTS && busy == NULL; i++) {
            if (sTex[i].size != 0 && sFrames - sTex[i].last < 2 && sTex[i].at < sPoolAt + size && sPoolAt < sTex[i].at + sTex[i].size) {
                busy = &sTex[i];
            }
        }
        if (busy != NULL) {
            sPoolAt = busy->at + busy->size;
            continue;
        }
        for (i = 0; i < TEX_SLOTS; i++) {
            if (sTex[i].size != 0 && sTex[i].at < sPoolAt + size && sPoolAt < sTex[i].at + sTex[i].size) {
                sTex[i].size = 0;
                sStatEvicted++;
            }
            if (slot < 0 || (sTex[slot].size != 0 && (sTex[i].size == 0 || sTex[i].last < sTex[slot].last))) {
                slot = i;
            }
        }
        if (sTex[slot].size != 0 && sFrames - sTex[slot].last < 2) {
            return NULL;
        }
        sTex[slot].at = sPoolAt;
        sTex[slot].size = size;
        sPoolAt += size;
        return &sTex[slot];
    }
    return NULL;
}

static uint32_t argb(uint32_t c) { /* Gs_Expand's order to the RSX's; the alpha stays as the GS has it */
    return (c & 0xFF00FF00u) | (c & 0xFF) << 16 | ((c >> 16) & 0xFF);
}

/* A palette of 256 colours as a row of texels, by the byte the RSX has: of an alpha, 255 for 0x80 (gs.fcg), so an
   object's number is about half of it, and the odd ones are free for the keys. 0: there is no room. */
static uint32_t table_get(const GsTex0 *t0, int fog) {
    static uint32_t key[4], last;
    uint32_t k[4] = {t0->cbp << 8 | t0->cpsm, clut_hash(t0->cbp, t0->cpsm, 256), (uint32_t)(fog | sKeyed << 1), sFrames}, i, *px, *keep;

    if (last != 0 && memcmp(k, key, sizeof(k)) == 0) {
        return last;
    }
    if (sTables == TABLES) {
        return 0;
    }
    px = sTable + (sHalf * TABLES + sTables) * 256;
    last = sTableOff + (sHalf * TABLES + sTables) * 1024;
    sTables++;
    memcpy(key, k, sizeof(k));
    sTableTurn ^= 1;
    sTableIs[sTableTurn] = last;
    keep = sTableData[sTableTurn];
    for (i = 0; i < 256; i++) {
        uint32_t id = fog || i == 255 ? i : sKeyed && (i & 1) && i <= 21 ? 0xF4 + i / 2 : (i * 128 + 127) / 255, c, a;
        id = (id & 0xE7) | (id & 8) << 1 | (id & 0x10) >> 1; /* the GS's order of a palette */
        c = argb(Gs_Expand(Gs_VramRead(t0->cbp, 1, t0->cpsm, id & 15, id >> 4), t0->cpsm));
        a = c >> 24;
        px[i] = keep[i] = (c & 0xFFFFFF) | (a >= 0x80 ? 255 : a * 255 / 128) << 24;
    }
    return last;
}

/* A fog and, over all of it, an alpha by the same depth (GfxDepthFog_Draw, the sky's glare): the RSX does both at once with
   the colours of the first table and the alpha of the second. The first is in the ring, the second is all of the run. */
static void tables_join(const State *s, const GsVertex *v) {
    static u32 *first;
    static uint32_t draw, tex, table, strips;
    const uint32_t *a, *b;
    uint32_t i, *px;

    strips = v[0].x > 0.0f ? strips + 1 : 1;
    if (!sCovered || sRunCount != strips * 6) {
        return;
    }
    a = sTableData[sTableTurn ^ 1];
    b = sTableData[sTableTurn];
    if (s->tex == sDepthOff && s->mask == GCM_COLOR_MASK_A && s->blend == 0 && s->bit7 == 0 && sTableIs[sTableTurn] == s->table) {
        for (i = 0; i < 256 && b[i] >> 24 == 0; i++) {}
        sNearZ = i > 0 && i < 256 && s->func[1] == -255.0f ? (float)((257 - i) << 8) : 0.0f; /* state_make's numbers for the fog; a table's step more */
        if (first != NULL && first == sTableWas && draw + 1 == gListCount[COUNT_DRAWS] - sOnlyAlpha && tex == s->tex && sTableIs[sTableTurn ^ 1] == table && sTables < TABLES) {
            px = sTable + (sHalf * TABLES + sTables) * 256;
            for (i = 0; i < 256; i++) {
                px[i] = (a[i] & 0xFFFFFF) | (b[i] & 0xFF000000u);
            }
            *first = sTableOff + (sHalf * TABLES + sTables++) * 1024;
            sRunCount = 0;
        }
    }
    first = (s->mask & GCM_COLOR_MASK_A) ? sTableAt : NULL;
    draw = gListCount[COUNT_DRAWS] - sOnlyAlpha;
    tex = s->tex;
    table = s->table;
}

/* Tex.cut. The filter takes a texel up to half a texel beyond its sides; and a sixteenth, for what the RSX rounds. */
static void cut_get(Tex *t, const uint32_t *px, uint32_t pitch, uint32_t tw, uint32_t th) {
    int m[8] = {4096, -4096, 4096, -4096, 4096, -4096, 4096, -4096}, x, y, i;
    static const float more[8] = {-0.5625f, 1.5625f, -0.5625f, 1.5625f, -1.0625f, 3.0625f, -2.0625f, 2.0625f};

    if (tw * th > 64 * 64 || tw < 16 || th < 16) {
        return;
    }
    for (y = 0; y < (int)th; y++, px += pitch) {
        for (x = 0; x < (int)tw; x++) {
            if (px[x] >> 24 != 0) {
                const int at[4] = {x, y, x + y, x - y};
                for (i = 0; i < 4; i++) {
                    m[2 * i] = at[i] < m[2 * i] ? at[i] : m[2 * i];
                    m[2 * i + 1] = at[i] > m[2 * i + 1] ? at[i] : m[2 * i + 1];
                }
            }
        }
    }
    for (i = 0; i < 8; i++) {
        t->cut[i] = (float)m[i] + more[i];
    }
    t->trimmed = m[0] > 0 && m[1] < (int)tw - 1 && m[2] > 0 && m[3] < (int)th - 1; /* (what touches a side may show on the other) */
}

/* A stage's texture of 256 x 256 that is seen small makes the RSX go to memory for every pixel: a third of what a stage took.
   So it has halves of it to choose from, unless an alpha test cuts holes in it, which would close. `px` is used up.
   Where they begin is after each other, as the RSX has them. */
static uint32_t halves(uint32_t *to, uint32_t *px, uint32_t w, uint32_t h, uint32_t pitch) {
    uint32_t n, x, y;

    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            if ((px[y * pitch + x] ^ px[0]) >> 24 != 0) {
                return 1;
            }
        }
    }
    for (n = 1; n < TEX_LEVELS && w > 8 && h > 8; n++) {
        to += w * h;
        w /= 2;
        h /= 2;
        for (y = 0; y < h; y++) {
            const uint32_t *a = px + 2 * y * pitch, *b = a + pitch;
            uint32_t *o = px + y * (pitch / 2);
            for (x = 0; x < w; x++, a += 2, b += 2) { /* a mean rounded down of two rounded up */
                uint32_t c = (a[0] | a[1]) - (((a[0] ^ a[1]) & 0xFEFEFEFEu) >> 1), d = (b[0] | b[1]) - (((b[0] ^ b[1]) & 0xFEFEFEFEu) >> 1);
                o[x] = (c & d) + (((c ^ d) & 0xFEFEFEFEu) >> 1);
            }
        }
        pitch /= 2;
        swizzle(to, px, w, h, pitch);
    }
    return n;
}

/* A triangle of one colour cut to where its texture has something. How many corners are left of the up to 11. */
static int trim(GsVtx *p, const Tex *t) {
    static const float kx[8] = {1.0f, -1.0f, 0.0f, 0.0f, 1.0f, -1.0f, 1.0f, -1.0f}, ky[8] = {0.0f, 0.0f, 1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f};
    float w = (float)(t->dim >> 16), h = (float)(t->dim & 0xFFFF);
    GsVtx out[12];
    int n = 3, k, i, m;

    for (i = 0; i < 3; i++) { /* only where it does not repeat */
        if (fabsf(p[i].s - 0.5f * p[i].q) > 0.501f * p[i].q || fabsf(p[i].t - 0.5f * p[i].q) > 0.501f * p[i].q) {
            return n;
        }
    }
    for (k = 0; k < 8 && n >= 3; k++) {
        float d[12], c = (k & 1) ? -t->cut[k] : t->cut[k], least = 0.0f;
        for (i = 0; i < n; i++) {
            d[i] = kx[k] * p[i].s * w + ky[k] * p[i].t * h - c * p[i].q;
            least = d[i] < least ? d[i] : least;
        }
        if (least >= 0.0f) {
            continue;
        }
        for (i = m = 0; i < n; i++) {
            int j = i + 1 < n ? i + 1 : 0, a = i, b = j;
            if (d[i] >= 0.0f) {
                out[m++] = p[i];
            }
            if ((d[i] >= 0.0f) != (d[j] >= 0.0f)) { /* the same way round for the triangle on the other side of this edge */
                float f;
                if (p[a].x > p[b].x || (p[a].x == p[b].x && p[a].y > p[b].y)) {
                    a = j;
                    b = i;
                }
                f = d[a] / (d[a] - d[b]);
                out[m] = p[a];
                out[m].x += (p[b].x - p[a].x) * f;
                out[m].y += (p[b].y - p[a].y) * f;
                out[m].z += (p[b].z - p[a].z) * f;
                out[m].s += (p[b].s - p[a].s) * f;
                out[m].t += (p[b].t - p[a].t) * f;
                out[m++].q += (p[b].q - p[a].q) * f;
            }
        }
        n = m;
        memcpy(p, out, (size_t)n * sizeof(*p));
    }
    return n;
}

/* The texture of the state in force (gs_draw.c texture_get), decoded if its content was not seen before. */
static const Tex *tex_get(int ctx) {
    static Tex *last;
    static uint16_t find[8 * TEX_SLOTS]; /* a slot to look at first, by hash */
    const GsTex0 *d = &gGs.tex0d[ctx];
    uint64_t t0 = gGs.tex0[ctx] & 0x1FFFFFFFFFFFFFFFull, texa = gGs.texa;
    uint32_t tw = 1u << (d->tw < 10 ? d->tw : 10), th = 1u << (d->th < 10 ? d->th : 10), bits = (uint32_t)Gs_PsmBits(d->psm);
    int indexed = d->psm == 0x13 || d->psm == 0x14; /* (the other formats of 8 and 4 bits lie in pages of 32) */
    uint32_t pageW = indexed ? 128 : 64, pageH = d->psm == 0x14 ? 128 : indexed || bits == 16 ? 64 : 32, row = (d->tbw ? d->tbw : 1) >> indexed;
    uint32_t gen = 0, i, x, y, h, pitch, lut[256], swizzled = (sOptions & RSX_SWIZZLE) && sScratch != NULL && tw * th <= SCRATCH;
    Tex *t;

    for (y = 0; y < th; y += pageH) { /* the pages that vram_rw (gs_core.c) reads it from */
        for (x = 0; x < tw; x += pageW) {
            for (i = d->tbp / 32 + y / pageH * row + x / pageW, h = 0; h <= ((d->tbp & 31) != 0); h++) {
                gen = (gen ^ Gs_PageHash(i + h)) * 16777619u + 1;
            }
        }
    }
    if (bits <= 8) {
        gen = (gen ^ clut_hash(d->cbp, d->cpsm, bits == 8 ? 256 : 16)) * 16777619u;
    }
#define TEX_IS(p) ((p)->size != 0 && (p)->gen == gen && (p)->tex0 == t0 && (p)->texa == texa && (p)->swizzled == swizzled)
    if (last != NULL && TEX_IS(last)) {
        last->last = sFrames;
        return last;
    }
    h = (uint32_t)(((t0 ^ (texa * 0x9E3779B97F4A7C15ull) ^ ((uint64_t)gen << 17)) * 0xD6E8FEB86659FD93ull) >> 40) & (8 * TEX_SLOTS - 1);
    t = &sTex[find[h]];
    if (!TEX_IS(t)) {
        Tex *old = NULL; /* the same texture with other content, which no frame uses any more: its place */
        for (t = sTex; t < sTex + TEX_SLOTS && !TEX_IS(t); t++) {
            if (t->size != 0 && t->tex0 == t0 && t->texa == texa && sFrames - t->last >= 2) {
                old = t;
            }
        }
        if (t == sTex + TEX_SLOTS) {
            uint8_t *px;
            uint32_t size;
            int part = ListPart(PART_TEXTURE), more = sStage && swizzled && (sOptions & RSX_HALVES);

            pitch = (tw * 4 + 15) & ~15u; /* as Rsx_TextureDesc has it */
            size = (pitch * th * (more ? 4 : 3) / 3 + 127) & ~127u;
            t = old != NULL && old->size >= size ? old : tex_alloc(size);
            if (t == NULL) {
                ListPart(part);
                return NULL;
            }
            for (i = 0; bits <= 8 && i < (1u << bits); i++) {
                uint32_t n = bits == 8 ? (i & 0xE7) | (i & 8) << 1 | (i & 0x10) >> 1 : i; /* the GS's order of a palette */
                lut[i] = argb(Gs_Expand(bits == 8 ? Gs_VramRead(d->cbp, 1, d->cpsm, n & 15, n >> 4) : Gs_VramRead(d->cbp, 1, d->cpsm, n & 7, n >> 3), d->cpsm));
            }
            px = swizzled ? (uint8_t *)sScratch : sPool + t->at;
            for (y = Gs_DecodeIndexed(d->tbp, d->tbw, d->psm, tw, th, lut, (uint32_t *)px, pitch) ? th : 0; y < th; y++, px += pitch) {
                for (x = 0; x < tw; x++) {
                    uint32_t c = Gs_VramRead(d->tbp, d->tbw, d->psm, x, y);
                    ((uint32_t *)px)[x] = bits <= 8 ? lut[c] : argb(Gs_Expand(c, d->psm));
                }
            }
            t->trimmed = 0;
            if (swizzled) {
                cut_get(t, sScratch, pitch / 4, tw, th);
                swizzle((uint32_t *)(void *)(sPool + t->at), sScratch, tw, th, pitch / 4);
            }
            t->levels = more ? halves((uint32_t *)(void *)(sPool + t->at), sScratch, tw, th, pitch / 4) : 1;
            t->swizzled = swizzled;
            t->key = bits <= 8 && lut[0] >> 24 >= 0xF4 && lut[0] >> 24 != 0xFF ? lut[0] >> 24 : 0;
            for (i = 1; t->key != 0 && i < (1u << bits); i++) {
                t->key = lut[i] >> 24 == t->key ? t->key : 0;
            }
            t->tex0 = t0;
            t->texa = texa;
            t->gen = gen;
            t->dim = tw << 16 | th;
            sTexNew = 1;
            sStatNew++;
            sStatTexels += tw * th;
            ListPart(part);
        }
        find[h] = (uint16_t)(t - sTex);
    }
#undef TEX_IS
    t->last = sFrames;
    last = t;
    return t;
}

/* TEST.ATST on whole alphas (0x80 = 1.0) as a test on the RSX's 0..255 (0x80 = 255): between two of them. */
static void alpha_test(const GsTest *te, State *s) {
#define BELOW(r) ((r) > 0x80 ? 255u : ((r) * 255u - 64u) / 128u)
    uint32_t r = te->aref;

    s->afunc = GCM_ALWAYS;
    if (!te->ate || te->afail != 0) { /* (a failure that writes a part of the pixel: as the PC, not tested) */
        return;
    }
    switch (te->atst) {
    case 0: s->afunc = GCM_NEVER; break;
    case 6: r++; /* > r, >= r + 1 */ /* fallthrough */
    case 5: if (r != 0) { s->afunc = GCM_GEQUAL; s->aref = BELOW(r); } break;
    case 3: r++; /* fallthrough */
    case 2: s->afunc = r != 0 ? GCM_LESS : GCM_NEVER; s->aref = BELOW(r); break;
    case 4: s->afunc = r == 0 ? GCM_LESS : GCM_EQUAL; s->aref = r == 0 ? 1 : r > 0x80 ? 255 : r * 255 / 128; break;
    case 7: s->afunc = r == 0 ? GCM_GEQUAL : GCM_NOTEQUAL; s->aref = r == 0 ? 1 : r > 0x80 ? 255 : r * 255 / 128; break;
    default: break;
    }
#undef BELOW
}

static void gs_vertex(GsVtx *o, float x, float y, float z, const uint8_t *c, float s, float t, float q) {
    o->x = x; o->y = y; o->z = z;
    memcpy(o->c, c, 4);
    o->s = s; o->t = t; o->q = q;
}

static GsVtx *gs_room(uint32_t type, uint32_t n) {
    GsVtx *o = sGsVerts + sHalf * GS_VERTS + sGsUsed;

    if (type != sRunType) {
        run_flush();
        sRunType = type;
    }
    if (sRunCount == 0) {
        sRunFirst = sGsUsed;
    }
    sGsUsed += n;
    sRunCount += n;
    return o;
}

static void gs_rect(float x0, float y0, float x1, float y1, float z, const uint8_t *c, float s0, float t0, float s1, float t1) {
    GsVtx *o = gs_room(GCM_TYPE_TRIANGLES, 6);

    gs_vertex(o + 0, x0, y0, z, c, s0, t0, 1.0f);
    gs_vertex(o + 1, x1, y0, z, c, s1, t0, 1.0f);
    gs_vertex(o + 2, x0, y1, z, c, s0, t1, 1.0f);
    gs_vertex(o + 3, x1, y0, z, c, s1, t0, 1.0f);
    gs_vertex(o + 4, x1, y1, z, c, s1, t1, 1.0f);
    gs_vertex(o + 5, x0, y1, z, c, s0, t1, 1.0f);
}

/* Program, state and constants of the GS's own primitives; the run goes on if nothing changes. */
static void gs_state(const State *s, float w, float h) {
    float c[6][4] = {{2.0f / w, -2.0f / h, -1.0f, 1.0f}};

    memcpy(c[2], s->func, 16);
    c[5][3] = (float)((s->blend >> 9) & 1);
    if (sClear.what != 0 || sProg != PROG_GS || !sHaveNow || memcmp(s, &sNow, sizeof(*s)) != 0) {
        run_flush();
        set_prog(PROG_GS);
        apply(s);
        set_consts(24, 6, c[0]);
    }
}

static State plain_state(uint32_t w, uint32_t h) {
    State s;

    memset(&s, 0, sizeof(s));
    s.tex = sWhiteOff;
    s.texdim = 1u << 16 | 1u;
    s.texmode = GCM_TEXTURE_CLAMP_TO_EDGE << 8 | GCM_TEXTURE_CLAMP_TO_EDGE << 16;
    s.zfunc = GCM_ALWAYS;
    s.afunc = GCM_ALWAYS;
    s.mask = GCM_COLOR_MASK_R | GCM_COLOR_MASK_G | GCM_COLOR_MASK_B | GCM_COLOR_MASK_A;
    s.sw = w;
    s.sh = h;
    s.func[2] = 1.0f;
    return s;
}

/* The picture as it is now into one of its copies. */
static void picture_copy(uint32_t at) {
    static const uint8_t one[4] = {0x80, 0x80, 0x80, 0x80};
    State s = plain_state(sSurf[at].tw, lines(at));
    float uv[4] = {0.0f, 0.0f, 1.0f, (float)PIC_H / sSurf[AT_PIC].rows};
    int i;

    sSurf[at].ok = sGsUsed + 12 <= GS_VERTS;
    if (!sSurf[at].ok) {
        return;
    }
    s.at = at;
    s.tex = sSurf[AT_PIC].off;
    s.texdim = (uint32_t)sSurf[AT_PIC].tw << 16 | sSurf[AT_PIC].th;
    s.func[0] = 1.0f;
    s.func[2] = 0.0f;
    if (at == AT_SMALL) { /* a pixel: the four texels round the place where the GS samples it (pass_begin's sixteenth) */
        s.texmode |= 1;
        for (i = 0; i < 4; i++) {
            uv[i] -= 1.0f / 16.0f / (i & 1 ? PIC_H : PIC_W);
        }
    }
    if (at == AT_SNAP && sSurf[AT_OUT].ok) { /* with its HUD; at the GS's size, out of the middle of every pixel */
        s.tex = sSurf[AT_OUT].off;
        s.texdim = sOut[0] << 16 | sOut[1];
        s.texmode |= 1;
        for (i = 0; i < 2; i++) {
            uv[i] = ((float)sOut[2 + i] + (large(at) ? 0.0f : (float)sOut[4 + i] / (i ? PIC_H : PIC_W) * 7.0f / 16.0f)) / (float)sOut[i];
            uv[2 + i] = uv[i] + (float)sOut[4 + i] / (float)sOut[i];
        }
    }
    alpha_read(&s);
    section(SEC_COPIES);
    surface(at);
    followed(&s, NULL);
    gs_state(&s, PIC_W, PIC_H);
    gs_rect(0.0f, 0.0f, PIC_W, PIC_H, 0.0f, one, uv[0], uv[1], uv[2], uv[3]);
}

/* The small picture for the smoke: empty, and with the depth of the scene. */
static int low_begin(void) {
    static const uint8_t one[4] = {0x80, 0x80, 0x80, 0x80};
    State s = plain_state(PIC_W, PIC_H);

    if (sLows == 2 || sGsUsed + 1024 > GS_VERTS) {
        return 0;
    }
    s.at = AT_LOWZ;
    s.tex = sDepthOff;
    s.texdim = (uint32_t)sSurf[AT_PIC].tw << 16 | sSurf[AT_PIC].th;
    s.func[0] = 1.0f;
    s.func[2] = 0.0f;
    surface(AT_LOWZ);
    followed(&s, NULL);
    gs_state(&s, PIC_W, PIC_H);
    gs_rect(0.0f, 0.0f, PIC_W, PIC_H, 0.0f, one, 0.0f, 0.0f, 1.0f, (float)PIC_H / sSurf[AT_PIC].rows);
    surface(AT_LOW);
    memset(&sClear, 0, sizeof(sClear));
    sClear.what = GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A;
    sClear.colour = 0xFF000000u;
    sClear.x1 = PIC_W;
    sClear.y1 = PIC_H;
    run_flush();
    memset(sLowBox, 0, sizeof(sLowBox));
    sLow = 1;
    sLows++;
    return 1;
}

static void low_end(void) {
    static const uint8_t one[4] = {0x80, 0x80, 0x80, 0x80};
    const float move = 7.0f / 16.0f / PIC_W; /* pass_begin's, taken back */
    int section_was = sSection, i, k;

    sLow = 0;
    section(SEC_EFFECTS);
    surface(AT_PIC);
    for (i = 0; i < 2; i++) {
        State s = plain_state(0, 0);
        int box[4], side[4] = {sLowBox[i].x, sLowBox[i].y, sLowBox[i].x + sLowBox[i].w, sLowBox[i].y + sLowBox[i].h};

        if (sLowBox[i].w == 0 || sLowBox[i].at[0] >= sLowBox[i].at[2] || sLowBox[i].at[1] >= sLowBox[i].at[3]) {
            continue;
        }
        for (k = 0; k < 4; k++) { /* a pixel of the small one more, for the filter */
            int v = (int)sLowBox[i].at[k] + (k < 2 ? -2 : 3), most = k & 1 ? PIC_H : PIC_W;
            box[k] = (int)edge(AT_PIC, k & 1, (uint32_t)(v < 0 ? 0 : v > most ? most : v));
            box[k] = k < 2 ? (box[k] > side[k] ? box[k] : side[k]) : (box[k] < side[k] ? box[k] : side[k]);
        }
        if (box[0] >= box[2] || box[1] >= box[3]) {
            continue;
        }
        s.sx = (uint32_t)box[0];
        s.sy = (uint32_t)box[1];
        s.sw = (uint32_t)(box[2] - box[0]);
        s.sh = (uint32_t)(box[3] - box[1]);
        s.tex = sSizeOff[0][1];
        s.texdim = PIC_W << 16 | PIC_ROWS;
        s.texmode |= 1;
        s.func[0] = 1.0f;
        s.func[2] = 0.0f;
        s.blend = 1u | 1u << 1 | 2u << 4; /* itself, and the picture by its alpha */
        s.mask &= ~GCM_COLOR_MASK_A;
        followed(&s, NULL);
        gs_state(&s, PIC_W, PIC_H);
        gs_rect(0.0f, 0.0f, PIC_W, PIC_H, 0.0f, one, move, move, 1.0f + move, (float)PIC_H / PIC_ROWS + move);
    }
    if (section_was >= 0) {
        section(section_was);
    }
}

/* A triangle of smoke, or of anything else that lies over the picture and leaves no depth: into the small picture, if
   this one is to have that. 0: nothing of it is in the view. */
static int low_takes(State *s, int ctx, const GsVertex *v) {
    const GsScissor *sc = &gGs.scissord[ctx];
    float x0 = v[0].x < v[1].x ? v[0].x : v[1].x, x1 = v[0].x < v[1].x ? v[1].x : v[0].x, y0 = v[0].y < v[1].y ? v[0].y : v[1].y, y1 = v[0].y < v[1].y ? v[1].y : v[0].y;
    float area = fabsf((v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[2].x - v[0].x) * (v[1].y - v[0].y)) * 0.5f, all, in;
    int i;

    if (s->zwrite || s->date != 0 || s->afunc != GCM_ALWAYS || (s->blend != 0x45 && s->blend != 0x215) || s->func[1] != 0.0f || s->func[3] != 0.0f ||
        s->tex - sPoolOff >= TEX_POOL || (s->bit7 != 0 && (int)s->bit7 - 1 != bit_now())) {
        return 1;
    }
    x0 = v[2].x < x0 ? v[2].x : x0;
    x1 = v[2].x > x1 ? v[2].x : x1;
    y0 = v[2].y < y0 ? v[2].y : y0;
    y1 = v[2].y > y1 ? v[2].y : y1;
    all = (x1 - x0) * (y1 - y0);
    x0 = x0 < sc->x0 ? sc->x0 : x0;
    y0 = y0 < sc->y0 ? sc->y0 : y0;
    x1 = x1 > sc->x1 + 1 ? sc->x1 + 1 : x1;
    y1 = y1 > sc->y1 + 1 ? sc->y1 + 1 : y1;
    if (x0 >= x1 || y0 >= y1) {
        return 0;
    }
    in = (x1 - x0) * (y1 - y0);
    sLowArea += all > in ? area * in / all : area;
    if (!sLowOn || !sLate || (int32_t)(sStatFrames - sAlphaWanted) < 0 || (!sLow && !low_begin())) {
        return 1;
    }
    for (i = 0; i < 2; i++) {
        if (sLowBox[i].w == 0) {
            sLowBox[i].x = (uint16_t)s->sx;
            sLowBox[i].y = (uint16_t)s->sy;
            sLowBox[i].w = (uint16_t)s->sw;
            sLowBox[i].h = (uint16_t)s->sh;
            sLowBox[i].at[0] = PIC_W;
            sLowBox[i].at[1] = PIC_H;
        }
        if (sLowBox[i].x == s->sx && sLowBox[i].y == s->sy && sLowBox[i].w == s->sw && sLowBox[i].h == s->sh) {
            break;
        }
    }
    if (i == 2) { /* a third view */
        return 1;
    }
    sLowBox[i].at[0] = x0 < sLowBox[i].at[0] ? x0 : sLowBox[i].at[0];
    sLowBox[i].at[1] = y0 < sLowBox[i].at[1] ? y0 : sLowBox[i].at[1];
    sLowBox[i].at[2] = x1 > sLowBox[i].at[2] ? x1 : sLowBox[i].at[2];
    sLowBox[i].at[3] = y1 > sLowBox[i].at[3] ? y1 : sLowBox[i].at[3];
    s->at = AT_LOW;
    s->sx = sc->x0;
    s->sy = sc->y0;
    s->sw = (sc->x1 < PIC_W ? sc->x1 + 1u : PIC_W) - sc->x0;
    s->sh = (sc->y1 < PIC_H ? sc->y1 + 1u : PIC_H) - sc->y0;
    s->bit7 = 0;
    s->mask = GCM_COLOR_MASK_R | GCM_COLOR_MASK_G | GCM_COLOR_MASK_B | GCM_COLOR_MASK_A;
    sAlphaLeft = 1; /* the picture's stays as it was */
    return 1;
}

/* gs_core.c Gs_StoreImage: the game reads back the frame that is shown, for a fade (stg_b.c ScrXfade_Capture). It
   stays here and the game is given black. */
int GsGpu_Snapshot(uint32_t fbp) {
    (void)fbp; /* there is one picture, the last that was drawn */
    if (!sOn || (sFresh && !sSurf[AT_OUT].ok)) {
        return 0;
    }
    sFade = 1;
    picture_copy(AT_SNAP);
    if (sCopy != NULL) { /* made of the last picture, which is there only once */
        Interp_Begin(0);
    }
    return sSurf[AT_SNAP].ok;
}

/* A pixel of the GS's picture in the picture, or in the display's buffer. */
static uint32_t edge(uint32_t at, int axis, uint32_t v) {
    uint32_t size = axis ? PIC_H : PIC_W, all = at == AT_OUT ? sOut[4 + axis] : axis ? lines(at) : sSurf[at].tw;
    return (at == AT_OUT ? sOut[2 + axis] : 0) + (v * all + size / 2) / size;
}

/* Whether a frame's memory has room for another draw. */
static int room(void) {
    if (sVuUsed + 1024 > VU_VERTS || sGsUsed + 12 > GS_VERTS || (sPass && (uint32_t)(sCtx->current - sCmdStart) > CMD_WORDS)) {
        sStatSkip[SKIP_ROOM]++, gListCount[COUNT_ROOM]++; /* the frame before is still being drawn: there is nothing to wait for but it */
        return 0;
    }
    return 1;
}

static int sCopied; /* the first of the strips of a copy has made it */

/* The GS's state for a primitive as the RSX's (gs_draw.c draw_state, pipeline_get). 0: it is not drawn; 2: it is as long
   as the registers and sStateGen are the same (a texture of GS memory, or none, into the picture). */
static int state_make(int ctx, State *s) {
    static const uint32_t zf[4] = {GCM_NEVER, GCM_ALWAYS, GCM_GEQUAL, GCM_GREATER};
    const GsFrame *fr = &gGs.framed[ctx];
    const GsTest *te = &gGs.testd[ctx];
    const GsScissor *sc = &gGs.scissord[ctx];
    const GsTex0 *t0 = &gGs.tex0d[ctx];
    uint32_t zbp = gGs.zbufd[ctx].zbp, m = fr->fbmsk, x1, y1, at, from = AT_IDS;
    int tme = gGs.primd.texture, table, fade;

    for (at = fr->fbp == (uint32_t)gGsMainFbp ? AT_PIC : AT_150; at < AT_IDS; at++) {
        if (at == AT_PIC || (sSurf[at].fbp == fr->fbp && sSurf[at].w == fr->fbw * 64u)) {
            break;
        }
    }
    gListCount[COUNT_STATES]++;
    if (fr->fbp != zbp) {
        sStateGen += sDrawn[fr->fbp] != gGsPageGen[fr->fbp] + 1;
        sDrawn[fr->fbp] = gGsPageGen[fr->fbp] + 1;
    } else if (tme && Gs_PsmBits(fr->psm) != 16) { /* the depth page's spare byte: a fog out of the depth, or the picture's alpha */
        sFog = t0->psm == 0x1B;
        if (!sFog && !sCopied) {
            sIds = IDS_LIVE;
            sLate = 1;
            sCopied = 1;
        }
    }
    if (fr->fbp == sSurf[AT_150].fbp && tme && t0->psm == 0x1B && Gs_PsmBits(fr->psm) == 16) { /* the outline's own (below) */
        sEdge = table_get(t0, 0);
        sStateGen++;
    }
    /* passes that only mean something in the PS2's memory: a 16-bit view of the picture, the depth page drawn into or
       read, the top byte of a buffer as an index. But that byte of the depth page, through a palette, is a table */
    table = tme && t0->psm == 0x1B && t0->tbp / 32 == zbp && at == AT_PIC;
    fade = tme && t0->psm == 1 && t0->tbp / 32 == zbp; /* and the frame a cut fades from is uploaded there */
    if (Gs_PsmBits(fr->psm) == 16 || fr->fbp == zbp ||
        (tme && !table && !fade && ((t0->psm & 0x30) == 0x30 || t0->tbp / 32 == zbp || t0->psm == 0x1B || t0->psm == 0x24 || t0->psm == 0x2C))) {
        if (at != AT_PIC && at != AT_IDS) {
            sSurf[at].ok = 0;
        }
        sStatSkip[SKIP_PASS]++;
        return 0;
    }
    sCopied = 0;
    if (fade) {
        from = sSurf[AT_SNAP].ok ? AT_SNAP : AT_IDS;
    } else if (tme && !table && (t0->tbp & 31) == 0 && sDrawn[t0->tbp / 32] == gGsPageGen[t0->tbp / 32] + 1) { /* one of the surfaces */
        for (from = t0->tbp / 32 == (uint32_t)gGsMainFbp ? AT_PIC : AT_150; from < AT_IDS; from++) {
            if ((from == AT_PIC || sSurf[from].fbp == t0->tbp / 32) && sSurf[from].w == t0->tbw * 64u) {
                break;
            }
        }
        if (from == AT_IDS || from == at || !sSurf[from].ok || t0->psm > 1) {
            at = AT_IDS;
        }
    }
    if (at == AT_IDS) {
        for (at = AT_150; at < AT_IDS; at++) { /* a work page that missed a pass */
            sSurf[at].ok &= sSurf[at].fbp != fr->fbp;
        }
        sStatSkip[SKIP_WORK]++;
        return 0;
    }
    x1 = sc->x1 < sSurf[at].w ? sc->x1 + 1u : sSurf[at].w;
    y1 = sc->y1 < sSurf[at].h ? sc->y1 + 1u : sSurf[at].h;
    if (sc->x0 >= x1 || sc->y0 >= y1) {
        return 0;
    }
    /* a work page put back over the picture, switched off as on the PC (gs_draw.c draw_state): the glow is added, the
       distance's blur goes by the alpha of the picture */
    if (at == AT_PIC && from >= AT_150 && from < AT_IDS && gGs.primd.abe &&
        (((uint8_t)gGs.alpha[ctx] == 0x68 && Port_FxOff(8)) || ((uint8_t)gGs.alpha[ctx] == 0x54 && Port_FxOff(16)))) {
        return 0;
    }
    if (!room()) {
        return 0;
    }
    memset(s, 0, sizeof(*s));
    s->sx = sc->x0;
    s->sy = sc->y0;
    s->sw = x1 - sc->x0;
    s->sh = y1 - sc->y0;
    s->tex = sWhiteOff;
    s->texdim = 1u << 16 | 1u;
    s->texmode = GCM_TEXTURE_CLAMP_TO_EDGE << 8 | GCM_TEXTURE_CLAMP_TO_EDGE << 16;
    s->func[2] = 1.0f;
    s->blend = blend_key(gGs.alpha[ctx], gGs.primd.abe);
    s->blendc = (gGs.alphad[ctx].fix >= 0x80 ? 255u : gGs.alphad[ctx].fix * 255u / 128u) * 0x01010101u;
    s->zfunc = zf[te->zte ? te->ztst : 1];
    s->zwrite = !gGs.zbufd[ctx].zmsk;
    s->mask = ((m & 0xFF) != 0xFF ? GCM_COLOR_MASK_R : 0) | ((m & 0xFF00) != 0xFF00 ? GCM_COLOR_MASK_G : 0) |
              ((m & 0xFF0000) != 0xFF0000 ? GCM_COLOR_MASK_B : 0) | ((m & 0xFF000000u) != 0xFF000000u ? GCM_COLOR_MASK_A : 0);
    alpha_test(te, s);
    s->date = te->date ? 1u + te->datm : 0;
    s->bit7 = (gGs.fba[ctx] & 1) && (s->mask & GCM_COLOR_MASK_A) ? 2 : 0;
    s->at = at;
    if (at != AT_PIC) { /* no depth there, and nothing asks for its alpha's bit 7 */
        s->zfunc = GCM_ALWAYS;
        s->zwrite = s->date = s->bit7 = 0;
        sSurf[at].ok = 1;
    }
    if (table) {
        /* the passes that colour the picture, switched off: those that only write alpha feed the glow */
        if ((sFog && (s->mask & ~GCM_COLOR_MASK_A) && Port_FxOff(4)) || (t0->cbp == 0x3E94 && Port_FxOff(2))) {
            return 0;
        }
        s->fp = FP_TABLE;
        s->table = table_get(t0, sFog);
        s->tex = sFog ? sDepthOff : sSurf[sIds != IDS_COPY ? AT_PIC : AT_IDS].off;
        s->texdim = (uint32_t)sSurf[AT_PIC].tw << 16 | sSurf[AT_PIC].th;
        /* the fog (GfxDepthFog_Draw): 255 - depth / 256, and 0 from 0xFFFF on. The depth's three bytes are alpha, red
           and green when the buffer is read as a texture */
        s->func[0] = sFog ? -255.0f / 256.0f : 0.0f;
        s->func[1] = sFog ? -255.0f : 255.0f / 256.0f;
        s->func[2] = sFog ? 255.5f / 256.0f : 0.5f / 256.0f;
        if (s->table == 0 || (!sFog && sIds == IDS_COPY && !sSurf[AT_IDS].ok)) {
            sStatSkip[SKIP_ROOM]++, gListCount[COUNT_ROOM]++;
            return 0;
        }
    } else if (sEdge != 0 && at == AT_PIC && !tme && gGs.primd.abe && (uint8_t)gGs.alpha[ctx] == 0x52) {
        /* the last pass of the outline (ObjOutline_Draw): a dark rectangle by an alpha that those before it made out of
           the objects' numbers and the 16-bit page; here the program looks for the edges itself */
        if (Port_FxOff(1)) {
            return 0;
        }
        s->fp = FP_EDGE;
        s->table = sEdge;
        s->tex = sSurf[sIds != IDS_COPY ? AT_PIC : AT_IDS].off;
        s->texdim = (uint32_t)sSurf[AT_PIC].tw << 16 | sSurf[AT_PIC].th;
        s->func[0] = 128.0f / 255.0f;
        s->func[1] = 255.0f / 256.0f;
        s->func[2] = 0.5f / 256.0f;
        /* a GS pixel across, as wide as at 4:3 if there are pixels for it (gs_gl.c). Down: gpu_draw */
        s->func[3] = (large(AT_PIC) ? 1333.333f / (float)Port_PageAspectMilli() : 1.0f) / PIC_W;
        s->blend = 1u | 3u << 1 | 1u << 4 | 2u << 7; /* the picture less this */
        s->blendc = 0xFFFFFFFFu;
        s->mask &= ~GCM_COLOR_MASK_A;
    } else if (from != AT_IDS) {
        if (from == AT_PIC && large(AT_PIC)) {
            from = AT_SMALL;
            if (!sSurf[AT_SMALL].ok) {
                picture_copy(AT_SMALL);
            }
            if (!sSurf[AT_SMALL].ok) {
                sStatSkip[SKIP_ROOM]++, gListCount[COUNT_ROOM]++;
                return 0;
            }
        }
        sFade |= from == AT_SNAP;
        s->tex = sSurf[from].off;
        s->texdim = (uint32_t)sSurf[from].tw << 16 | sSurf[from].th;
    }
    if (tme && !table) {
        const Tex *t = from == AT_IDS ? tex_get(ctx) : NULL;
        uint32_t cl = (uint32_t)gGs.clamp[ctx] & 15;
        float k = from == AT_IDS ? 255.0f / 128.0f : 1.0f; /* a surface's alpha is as the RSX has it */

        if (t != NULL) {
            s->tex = sPoolOff + t->at;
            s->texdim = t->dim;
            s->cut = t->trimmed ? 1u + (uint32_t)(t - sTex) : 0;
        } else if (from == AT_IDS) {
            sStatSkip[SKIP_ROOM]++, gListCount[COUNT_ROOM]++;
            return 0;
        }
        s->texmode = gGs.tex1d[ctx].mmag | (t != NULL ? t->swizzled << 1 | (t->levels - 1) << 4 : 0) | (uint32_t)((cl & 3) ? GCM_TEXTURE_CLAMP_TO_EDGE : GCM_TEXTURE_REPEAT) << 8 |
                     (uint32_t)((cl & 12) ? GCM_TEXTURE_CLAMP_TO_EDGE : GCM_TEXTURE_REPEAT) << 16;
        /* gs.fcg's table */
        s->func[0] = t0->tcc && t0->tfx == 0 ? k : 0.0f;
        s->func[1] = t0->tcc && t0->tfx != 0 ? k : 0.0f;
        s->func[2] = !t0->tcc || t0->tfx == 2 ? 1.0f : 0.0f;
        s->func[3] = t0->tfx >= 2 ? 128.0f / 255.0f : 0.0f;
        if (from == AT_SNAP && s->func[0] != 0.0f) { /* 24 bits a pixel: TEXA's alpha. The copy has what the display's buffer had, which is anything */
            s->func[0] = 0.0f;
            s->func[2] = (float)(gGs.texa & 0xFF) / 128.0f;
        }
        if (t != NULL && t->key != 0 && s->mask == GCM_COLOR_MASK_A) {
            /* gfxm_d_c.c ObjDraw_AddClutPass: only its number, for GfxAlphaKey_Draw's tint. It is above 0x80, which is
               the most there is here: one of the bytes that no number up to 0x80 comes to instead (table_get) */
            s->func[0] = s->func[2] = 0.0f;
            s->func[1] = (float)(2 * (t->key - 0xF4) + 1) / (float)t->key;
            sKeyed = 1;
        }
    }
    if (!(s->mask & ~GCM_COLOR_MASK_A)) { /* (an alpha is written as it comes: nothing to read for it) */
        s->blend = 0;
    }
    if (at == AT_PIC) { /* or the same place in the display's buffer; there is no depth there, and nothing asks for it */
        s->at = sHud ? AT_OUT : AT_PIC;
        s->sx = edge(s->at, 0, sc->x0);
        s->sy = edge(s->at, 1, sc->y0);
        s->sw = edge(s->at, 0, x1) - s->sx;
        s->sh = edge(s->at, 1, y1) - s->sy;
    }
    return at == AT_PIC && from == AT_IDS && s->fp == FP_GS ? 2 : 1;
}

/* `s` is about to be drawn while the objects' numbers are only in the picture's alpha. The outline reads them and leaves
   them alone; a table over the whole picture reads each pixel before it writes it; an alpha of 0 all over it can wait for
   that table, which writes it again. Anything else: the copy is made. `zero`: the draw's alpha is 0. 0: there is nothing to draw. */
static int ids_keep(State *s, int zero) {
    int own = s->fp == FP_EDGE || (s->fp == FP_TABLE && s->tex != sDepthOff);

    if (sIds == IDS_LIVE && s->at == AT_PIC) {
        if (s->fp == FP_EDGE) {
            return 1;
        }
        if (own && s->blend == 0) {
            sIds = IDS_SPENT;
            sIdsOwe = 0;
            return 1;
        }
        if (own && s->blend == 0x45 && !sKeyed && s->table == sTableIs[sTableTurn]) { /* GfxAlphaKey_Draw with nobody that near */
            uint32_t i, any = 0;
            for (i = 0; i < 256; i++) {
                any |= sTableData[sTableTurn][i];
            }
            if (any == 0) {
                sIdsOwe = 1;
                return 0;
            }
        }
        if (zero && s->fp == FP_GS && s->tex == sWhiteOff && s->mask == GCM_COLOR_MASK_A && s->afunc == GCM_ALWAYS && s->date == 0 && s->zfunc == GCM_ALWAYS && !s->zwrite &&
            s->sx == 0 && s->sy == 0 && s->sw == sSurf[AT_PIC].tw && s->sh == lines(AT_PIC)) { /* shortcut: taken for one of the strips of Gfx_ClearScreen, which are never drawn by themselves */
            sIdsOwe = 1;
            s->mask = 0;
            return 1;
        }
        sIds = IDS_COPY;
        picture_copy(AT_IDS);
        s->tex = own ? sSurf[AT_IDS].off : s->tex;
    } else if (sIds == IDS_SPENT && s->at == AT_PIC && !(own && s->blend == 0)) {
        sIds = IDS_COPY;
        sSurf[AT_IDS].ok = 0;
    }
    if (sIdsOwe && !own) {
        sIdsOwe = 0;
        surface(AT_PIC);
        run_flush();
        memset(&sClear, 0, sizeof(sClear));
        sClear.what = GCM_CLEAR_A;
        sClear.x1 = sSurf[AT_PIC].tw;
        sClear.y1 = (int)lines(AT_PIC);
        run_flush();
    }
    return 1;
}

/* The same, remembered: a model's strips have few states between them, and to work one out takes the hashes of all the
   pages of its texture. */
static int state_get(int ctx, State *s) {
    static struct { uint64_t reg[11]; uint32_t gen; State s; } memo[128], *m;
    const uint64_t reg[11] = {gGs.tex0[ctx], gGs.prim, gGs.clamp[ctx], gGs.tex1[ctx], gGs.alpha[ctx], gGs.test[ctx],
                              gGs.scissor[ctx], gGs.frame[ctx], gGs.zbuf[ctx], gGs.fba[ctx], gGs.texa};
    uint32_t gen = gGsUploads + sStateGen, key = (uint32_t)reg[0] ^ (uint32_t)(reg[0] >> 32) * 31 ^ (uint32_t)reg[1] << 14 ^ (uint32_t)reg[4] << 5, i;
    uint64_t other;
    int part = ListPart(PART_STATE), made;

    m = &memo[key * 2654435761u >> 25];
    other = m->gen ^ gen;
    for (i = 0; i < 11; i++) {
        other |= m->reg[i] ^ reg[i];
    }
    if (other == 0) {
        sCopied = 0;
        *s = m->s;
        made = room();
    } else if ((made = state_make(ctx, s)) == 2 && gGsUploads + sStateGen == gen) {
        memcpy(m->reg, reg, sizeof(reg));
        m->gen = gen;
        m->s = *s;
    }
    ListPart(part);
    return made;
}

static float zmax_of(int ctx) {
    uint8_t psm = gGs.zbufd[ctx].zpsm;
    return psm == 0 ? 4294967295.0f : psm == 1 ? 16777215.0f : 65535.0f;
}

/* gs_draw.c put: half a step inside the GS's whole number, and the lead over what a vertex program draws. */
static float gs_depth(uint32_t v, double zmax) {
    float z = (float)(((double)v + 0.5 + sBias + ((double)v + Z_LEAD < zmax ? Z_LEAD : 0.0)) / zmax);
    return z < 1.0f ? z : 1.0f;
}

/* gs_draw.c packed2d: a piece of 2D art drawn larger than the GS does. The filter must not reach the next picture of
   the sheet: the coordinates end in the middle of the piece's first and last texel. shortcut: at the corners, so the
   art between them is stretched by a part of a texel, where the PC's fragment program holds each pixel. */
static void keep_inside(const GsVertex *v, int n, float st[3][3], const float size[2], int sprite) {
    int axis, k;

    for (axis = 0; axis < 2; axis++) {
        float pos[3], c[3], pmin, pmax, cmin, cmax, cAtMin, cAtMax, step, lo, hi;
        for (k = 0; k < n; k++) {
            pos[k] = axis ? v[k].y : v[k].x;
            c[k] = st[k][axis] / st[sprite ? 1 : k][2] * size[axis];
        }
        pmin = pmax = pos[0];
        cmin = cmax = cAtMin = cAtMax = c[0];
        for (k = 1; k < n; k++) {
            if (pos[k] < pmin) { pmin = pos[k]; cAtMin = c[k]; }
            if (pos[k] > pmax) { pmax = pos[k]; cAtMax = c[k]; }
            if (c[k] < cmin) { cmin = c[k]; }
            if (c[k] > cmax) { cmax = c[k]; }
        }
        step = pmax > pmin ? (cmax - cmin) / (pmax - pmin) : 0.0f; /* texels in a GS pixel */
        lo = floorf((cAtMax >= cAtMin ? cmin : cmin + step) + 1.0f / 64.0f) + 0.5f;
        hi = floorf(cAtMax >= cAtMin ? cmax - step + 1.0f / 64.0f : cmax - 1.0f / 64.0f) + 0.5f;
        if (hi <= lo) {
            if (cmax - cmin > 1.5f) {
                continue; /* a slice of a picture (gfxm_c.c Port_FeatherQuad): held, all of it would be one colour */
            }
            hi = lo;
        }
        for (k = 0; k < n; k++) {
            c[k] = c[k] < lo ? lo : c[k] > hi ? hi : c[k];
            st[k][axis] = c[k] / size[axis] * st[sprite ? 1 : k][2];
        }
    }
}

/* Rectangles of one value over whatever there is: the frame's clear (gs_sony.c), and the layers that a fight lays over the
   whole picture, up to three times the same one, to reset only its alpha: black without any alpha, or no colour written.
   The RSX has a command for it, which its early depth test needs to begin with. 1: taken. */
static int flat(int ctx, const State *s, const GsVertex *v, const uint8_t *c) {
    const uint32_t rgb = GCM_COLOR_MASK_R | GCM_COLOR_MASK_G | GCM_COLOR_MASK_B;
    int deep = s->at == AT_PIC, depth = deep && s->zwrite, i;
    float size[2] = {sSurf[s->at].w, sSurf[s->at].h}, all[2] = {(float)(s->at == AT_OUT ? sOut[4] : sSurf[s->at].tw), (float)(s->at == AT_OUT ? sOut[5] : lines(s->at))};
    float at[4] = {v[0].x < v[1].x ? v[0].x : v[1].x, v[0].y < v[1].y ? v[0].y : v[1].y, v[0].x < v[1].x ? v[1].x : v[0].x, v[0].y < v[1].y ? v[1].y : v[0].y};
    Clear n;
    int box[4];

    if (!(sOptions & RSX_CLEAR)) {
        return 0;
    }
    if (s->fp != FP_GS || s->tex != sWhiteOff || s->afunc != GCM_ALWAYS || s->date != 0 || (deep && s->zfunc != GCM_ALWAYS) ||
        (depth && (gGs.zbufd[ctx].zpsm != 1 || v[1].z > 0xFFFFF0)) || ((s->mask & rgb) != 0 && s->blend != 0 && (s->blend != 0x45 || c[3] != 0))) {
        return 0;
    }
    for (i = 0; i < 4; i++) { /* only whole pixels, of both sizes */
        float p = floorf(at[i] * all[i & 1] / size[i & 1] + 0.5f);
        if (at[i] < -4096.0f || at[i] > 4096.0f || at[i] != floorf(at[i]) || p * size[i & 1] != at[i] * all[i & 1]) {
            return 0;
        }
        box[i] = (int)p + (s->at == AT_OUT ? (int)sOut[2 + (i & 1)] : 0);
    }
    memset(&n, 0, sizeof(n));
    n.x0 = box[0] > (int)s->sx ? box[0] : (int)s->sx;
    n.y0 = box[1] > (int)s->sy ? box[1] : (int)s->sy;
    n.x1 = box[2] < (int)(s->sx + s->sw) ? box[2] : (int)(s->sx + s->sw);
    n.y1 = box[3] < (int)(s->sy + s->sh) ? box[3] : (int)(s->sy + s->sh);
    if (n.x0 >= n.x1 || n.y0 >= n.y1) {
        return 1;
    }
    n.what = ((s->mask & GCM_COLOR_MASK_A) ? GCM_CLEAR_A : 0) | (s->bit7 != 0 ? GCM_CLEAR_S : 0) | (depth ? GCM_CLEAR_Z : 0);
    n.colour = (c[3] >= 0x80 ? 255u : (c[3] * 255u + 64u) / 128u) << 24;
    n.depth = (depth ? (v[1].z + (uint32_t)Z_LEAD) << 8 : 0) | (s->bit7 == 2); /* gs_depth */
    if (s->blend == 0) {
        n.what |= ((s->mask & GCM_COLOR_MASK_R) ? GCM_CLEAR_R : 0) | ((s->mask & GCM_COLOR_MASK_G) ? GCM_CLEAR_G : 0) | ((s->mask & GCM_COLOR_MASK_B) ? GCM_CLEAR_B : 0);
        n.colour |= (uint32_t)c[0] << 16 | (uint32_t)c[1] << 8 | c[2];
    }
    if (n.what == 0) {
        return 1;
    }
    if (sClear.what == n.what && sClear.colour == n.colour && sClear.depth == n.depth && sClear.y0 == n.y0 && sClear.y1 == n.y1 &&
        n.x0 <= sClear.x1 && n.x1 >= sClear.x0) { /* the next strip, or the same one again */
        sClear.x0 = n.x0 < sClear.x0 ? n.x0 : sClear.x0;
        sClear.x1 = n.x1 > sClear.x1 ? n.x1 : sClear.x1;
        return 1;
    }
    run_flush();
    sClear = n;
    return 1;
}

/* fps60: gs_state for the stage's water or lava. It lies under or over the ground by next to nothing, and the ground of
   the picture between has another camera: left as it is, the lava came through the floor for that one picture. So it
   goes as a model of the stage that stands still, and one without a partner: the name is another in every step. */
static void surface_state(const State *s, int ctx, float zmax) {
    float m[4][4] = {{1.0f}, {0.0f, 1.0f}, {0.0f, 0.0f, zmax}, {(float)(gGs.xyoffset[ctx] & 0xFFFF) / 16.0f, (float)((gGs.xyoffset[ctx] >> 32) & 0xFFFF) / 16.0f, 0.0f, 1.0f}};
    float w = sSurf[s->at].w, h = sSurf[s->at].h;
    float c[6][4] = {{2.0f / w, -2.0f / h, 1.0f / zmax, 1.0f}, {-1.0f - m[3][0] * 2.0f / w, 1.0f + m[3][1] * 2.0f / h}};

    if (sClear.what != 0 || sProg != PROG_SURF || !sHaveNow || memcmp(s, &sNow, sizeof(*s)) != 0) {
        run_flush();
        set_prog(PROG_SURF);
        apply(s);
        memcpy(c[2], s->func, 16);
        c[5][3] = (float)((s->blend >> 9) & 1);
        set_consts(0, 4, m[0]);
        set_consts(24, 6, c[0]);
        between_draw(INTERP_STAGE, ctx, s, 0x10000000u | (gGsFrame & 0xFFFF), NULL);
    }
}

static void gpu_draw(int type, int ctx, const GsVertex *v) {
    const GsPrim *pr = &gGs.primd;
    const GsTex0 *t0 = &gGs.tex0d[ctx];
    int n = type == 6 || type == 1 ? 2 : type == 3 ? 3 : 1, i;
    float zmax = zmax_of(ctx), iw = 1.0f / (float)(1u << t0->tw), ih = 1.0f / (float)(1u << t0->th), st[3][3], near = 0.0f;
    uint8_t c[3][4];
    int plain = 0; /* where it has no alpha there is nothing to see of it */
    State s;

    if (!state_get(ctx, &s)) {
        return;
    }
    for (i = 0; i < n; i++) {
        memcpy(c[i], &v[pr->gouraud && type != 6 ? i : n - 1].r, 4);
        if (pr->texture && t0->tfx == 1) { /* decal: the texture's colour alone */
            c[i][0] = c[i][1] = c[i][2] = 0x80;
        }
        st[i][0] = pr->fst ? (float)v[i].u / 16.0f * iw : v[i].s;
        st[i][1] = pr->fst ? (float)v[i].v / 16.0f * ih : v[i].t;
        st[i][2] = pr->fst || v[i].q == 0.0f ? 1.0f : v[i].q;
    }
    for (i = 0; s.fp != FP_GS && i < n; i++) { /* the pixel's own place in the copy, or in the depth */
        st[i][0] = v[i].x / PIC_W;
        st[i][1] = v[i].y / sSurf[AT_PIC].rows;
        st[i][2] = 1.0f;
        if (s.fp == FP_EDGE) { /* a GS pixel down, over that across (edge.fp) */
            c[i][3] = (uint8_t)(128.0f / (sSurf[AT_PIC].rows * s.func[3]) + 0.5f);
        }
    }
    for (i = 0; s.tex == sSurf[AT_SNAP].off && i < n; i++) { /* the game takes its texture for one of PIC_ROWS */
        st[i][1] *= (float)PIC_ROWS / sSurf[AT_SNAP].rows;
    }
    if ((s.at == AT_PIC || s.at == AT_OUT) && s.bit7 == 0 && (s.mask & GCM_COLOR_MASK_A) && (!pr->texture || !t0->tcc) && (n < 2 || (c[0][3] ^ c[1][3]) < 0x80) &&
        (n < 3 || (c[0][3] ^ c[2][3]) < 0x80)) {
        s.bit7 = 1u + (c[0][3] >> 7);
    }
    if (sIds != IDS_COPY && !ids_keep(&s, type == 6 && c[0][3] == 0)) {
        return;
    }
    if (type == 3 && s.at == AT_PIC && s.fp == FP_GS && !pr->fst && !(gGs.primRaw & GS_PRIM_SURFACE) && large(AT_PIC) && !low_takes(&s, ctx, v)) {
        return;
    }
    if (large(s.at) && (type == 6 || pr->fst) && s.tex - sPoolOff < TEX_POOL) {
        const float size[2] = {(float)(1u << t0->tw), (float)(1u << t0->th)};
        keep_inside(v, n, st, size, type == 6);
    }
    section(section_of(&s));
    surface(s.at);
    if (type == 6 && flat(ctx, &s, v, c[0])) {
        return;
    }
    alpha_read(&s);
    if ((sOptions & RSX_CLEAR) && (s.at == AT_PIC || s.at == AT_OUT || s.at == AT_LOW)) {
        uint32_t k0 = s.blend >> 1 & 7, k1 = s.blend >> 4 & 7;

        if (s.bit7 != 0 && s.date == 0 && (int)s.bit7 - 1 == bit_now()) {
            s.bit7 = 0;
        }
        plain = s.fp == FP_GS && (s.blend & 0x181) == 1 && (k0 == 2 || k0 == 3) && (k1 == 1 || k1 == 4) && s.func[1] == 0.0f && (int32_t)(sStatFrames - sAlphaWanted) >= 0;
        /* half the smoke of a fight has no alpha at all, nor have most layers of its HUD: they would leave the colour as it
           is, and only their own alpha, or its bit 7 */
        if (plain && (c[0][3] | c[n > 1][3] | c[n - 1][3]) == 0) {
            if ((s.bit7 == 0 || s.bit7 == s.date) && (s.at == AT_OUT || !s.zwrite)) {
                sAlphaLeft = 1;
                return;
            }
            if (s.bit7 != 0 && s.bit7 != s.date && s.afunc == GCM_ALWAYS) {
                sAlphaLeft = 1;
                s.mask = s.blend = 0;
            }
        }
    }
    if (type == 6 && sNearZ > 0.0f && s.blend == 0xC5 && s.at == AT_PIC && s.zfunc == GCM_ALWAYS && !s.zwrite && !(s.mask & GCM_COLOR_MASK_A) && s.date == 0 && s.bit7 == 0) {
        near = sNearZ; /* the distance's blur goes by that alpha: the RSX need not look at what is near */
        s.zfunc = GCM_GEQUAL;
    }
    followed(&s, type == 6 ? v : NULL);
    if (sCopy != NULL && (gGs.primRaw & GS_PRIM_SURFACE) && type == 3 && s.at == AT_PIC) {
        surface_state(&s, ctx, zmax);
    } else {
        gs_state(&s, sSurf[s.at].w, sSurf[s.at].h);
    }
    if (type == 6) { /* two corners, Q and depth of the second */
        float d[2] = {v[1].x - v[0].x, v[1].y - v[0].y};
        for (i = 0; i < 2; i++) {
            /* pass_picture's sixteenth of a pixel taken back, and a little more than nothing for a coordinate that falls
               between two texels, as they do at 1:1 (a large surface is not moved) */
            float back = d[i] != 0.0f && s.fp == FP_GS && !large(s.at) ? (st[1][i] / st[1][2] - st[0][i] / st[1][2]) / d[i] / 16.0f - (s.texmode & 1 ? 0.0f : (i ? ih : iw) / 64.0f) : 0.0f;
            st[0][i] = st[0][i] / st[1][2] - back;
            st[1][i] = st[1][i] / st[1][2] - back;
        }
        gs_rect(v[0].x, v[0].y, v[1].x, v[1].y, near > 0.0f ? near / zmax : gs_depth(v[1].z, zmax), c[1], st[0][0], st[0][1], st[1][0], st[1][1]);
        if (s.fp == FP_TABLE) {
            tables_join(&s, v);
        }
    } else if (n == 1) {
        gs_rect(v[0].x, v[0].y, v[0].x + 1.0f, v[0].y + 1.0f, gs_depth(v[0].z, zmax), c[0], st[0][0] / st[0][2], st[0][1] / st[0][2],
                st[0][0] / st[0][2], st[0][1] / st[0][2]);
    } else {
        GsVtx p[12], *o;
        for (i = 0; i < n; i++) {
            gs_vertex(p + i, v[i].x, v[i].y, gs_depth(v[i].z, zmax), c[i], st[i][0], st[i][1], st[i][2]);
        }
        if (n == 3 && plain && s.cut != 0 && (s.at == AT_PIC || s.at == AT_LOW) && !s.zwrite && s.bit7 == 0 && s.func[2] == 0.0f && memcmp(c[0], c[1], 4) == 0 && memcmp(c[0], c[2], 4) == 0 &&
            st[0][2] > 0.0f && st[1][2] > 0.0f && st[2][2] > 0.0f && sGsUsed + 27 + 12 <= GS_VERTS &&
            fabsf((p[1].x - p[0].x) * (p[2].y - p[0].y) - (p[2].x - p[0].x) * (p[1].y - p[0].y)) > 512.0f) { /* smoke, and large: its corners are a quarter of it */
            n = trim(p, &sTex[s.cut - 1]);
            sAlphaLeft = 1;
        }
        if (n == 2) {
            memcpy(gs_room(GCM_TYPE_LINES, 2), p, 2 * sizeof(*p));
        }
        for (i = 1; i + 1 < n; i++) {
            o = gs_room(GCM_TYPE_TRIANGLES, 3);
            o[0] = p[0];
            o[1] = p[i];
            o[2] = p[i + 1];
        }
    }
}

void GsGpu_Draw(int type, int ctx, const GsVertex *v) {
    if (!GS_NO_PICTURE) {
        int part = ListPart(PART_RSX);

        gpu_draw(type, ctx, v);
        ListPart(part);
    }
}

/* Everything of a vertex program's draw but its vertices. `k`: scene.cgh's constants from `scale` on, k[3] and k[4] with
   the colour as the program makes it; those of the depth, the picture and the state are filled in here. */
static void vu_state(int prog, int ctx, const State *s, const float *consts, uint32_t nconsts, float k[7][4]) {
    float zmax = zmax_of(ctx), w = sSurf[s->at].w, h = sSurf[s->at].h;
    int i;

    k[0][0] = 2.0f / w;
    k[0][1] = -2.0f / h;
    k[0][2] = 1.0f / zmax;
    k[0][3] = 1.0f;
    k[1][0] = -1.0f - (float)(gGs.xyoffset[ctx] & 0xFFFF) / 16.0f * 2.0f / w;
    k[1][1] = 1.0f + (float)((gGs.xyoffset[ctx] >> 32) & 0xFFFF) / 16.0f * 2.0f / h;
    k[1][2] = sBias / zmax;
    k[1][3] = 0.0f;
    memcpy(k[2], s->func, 16);
    k[5][3] = (float)((s->blend >> 9) & 1);
    if (gGs.primd.texture && gGs.tex0d[ctx].tfx == 1) { /* decal: the texture's colour alone */
        for (i = 0; i < 3; i++) {
            k[3][i] = 1.0f;
            k[4][i] = 0.0f;
        }
    }
    if (sIds != IDS_COPY) {
        State own = *s;
        ids_keep(&own, 0);
    }
    alpha_read(s);
    section(s->at != AT_PIC ? section_of(s) : prog == PROG_VU4 ? SEC_STAGE : prog == PROG_VU0 ? SEC_FIGHTERS : SEC_PAGES);
    surface(s->at);
    followed(s, NULL);
    run_flush();
    set_prog(prog);
    apply(s);
    if (consts != NULL) {
        set_consts(0, nconsts, consts);
    }
    set_consts(24, 7, k[0]);
}

/* A strip of a vertex program. With `flags`, the low half of a position's last word says "no triangle ends here": the
   strip is drawn in pieces. `again`: what this returned for the same batch, whose vertices and constants are in place
   then; 0 for a new one. */
static uint32_t vu_draw(int prog, int ctx, const State *s, const float *v, uint32_t count, int flags, const float *consts, uint32_t nconsts, float k[7][4],
                        uint32_t again) {
    typedef uint32_t Quad __attribute__((vector_size(16), may_alias));
    uint32_t first = again != 0 ? again - 1 : sVuUsed, i, from = 0;
    VuVtx *o = sVuVerts + sHalf * VU_VERTS + first;

    vu_state(prog, ctx, s, again == 0 || (sConstKnown & 0xFFFFFF) != 0xFFFFFF ? consts : NULL, nconsts, k);
    gListCount[COUNT_STRIPS] += again == 0;
    if (again == 0) {
        int part = ListPart(PART_VERTS);

        if (((uintptr_t)v & 15) == 0) { /* video memory: the widest store there is, it is not cached */
            for (i = 0; i < count * 3; i++) {
                ((Quad *)o)[i] = ((const Quad *)v)[i];
            }
        } else {
            memcpy(o, v, count * sizeof(VuVtx));
        }
        for (i = 0; flags && i < count; i++) { /* where the flag is, the shader has the weight of the first bone */
            o[i].pos[3] = 1.0f;
        }
        sVuUsed += count;
        ListPart(part);
    }
    for (i = 2; i <= count; i++) {
        uint32_t flag = 1;

        if (i < count) {
            memcpy(&flag, &v[i * 12 + 3], 4);
            if (!flags || (flag & 0xFFFF) == 0) {
                continue;
            }
        }
        if (i - from >= 3) { /* the triangles that end before vertex i */
            rsxDrawVertexArray(sCtx, GCM_TYPE_TRIANGLE_STRIP, sHalf * VU_VERTS + first + from, i - from);
            sStatDraws[prog]++;
            gListCount[COUNT_DRAWS]++;
        }
        from = i - 1;
    }
    return first + 1;
}

/* fps60: which model the draw just made was of, and in which of the screen's halves (or in the page of a shadow). */
static void between_draw(int kind, int ctx, const State *s, uint32_t name, const float *corner) {
    if (sCopy != NULL) {
        Interp_Draw(kind, name, s->sx * 73856093u ^ s->sy * 19349663u ^ s->sw * 83492791u ^ s->sh * 2971215073u ^ s->at, corner);
        if (s->at == AT_PIC) {
            sPicOffset = gGs.xyoffset[ctx];
        }
    }
}

void GsGpu_DrawVu4(int ctx, const float *vertices, uint32_t count, const float *consts) {
    float k[7][4] = {{0}};
    State s;
    int i, part = ListPart(PART_RSX);

    sStage = 1;
    i = state_get(ctx, &s);
    sStage = 0;
    if (i) {
        for (i = 0; i < 4; i++) {
            k[4][i] = 1.0f / 128.0f;
        }
        vu_draw(PROG_VU4, ctx, &s, vertices, count, 0, consts, 4, k, 0);
        between_draw(INTERP_STAGE, ctx, &s, sCopy != NULL ? Interp_Name(vertices, count) : 0, vertices);
    }
    ListPart(part);
}

static void vu0_layer(int layer, const float *consts, float k[7][4]) {
    /* vu0.vcg's table: stsel.xyz, mode.xyz, the quadword with the colour (0: none), what of a vertex's colour counts */
    static const struct { float st[3], mode[3]; uint8_t colour, rgb, a; } kLayer[6] = {
        {{1.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, 22, 0, 0}, {{0.0f, 0.5f, 0.0f}, {1.0f, 0.0f, 0.0f}, 23, 0, 0},
        {{1.0f, 0.0f, 0.0f}, {0.0f, 2.0f, 1.0f}, 22, 0, 0}, {{1.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, 0, 1, 1},
        {{1.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, 22, 1, 0}, {{0.0f, 0.5f, 0.5f}, {0.0f, 0.0f, 0.0f}, 23, 0, 0}};
    int i;

    for (i = 0; i < 4; i++) {
        int own = i < 3 ? kLayer[layer].rgb : kLayer[layer].a;
        k[3][i] = own || kLayer[layer].colour == 0 ? 0.0f : consts[kLayer[layer].colour * 4 + i] / 128.0f;
        k[4][i] = own ? 1.0f / 128.0f : 0.0f;
    }
    memcpy(k[5], kLayer[layer].st, 12);
    memcpy(k[6], kLayer[layer].mode, 12);
}

void GsGpu_DrawVu0(int layer, int ctx, const float *vertices, uint32_t count, const float *consts) {
    static uint32_t before; /* gs_vu1.c hle_program0, 1: the second layer comes right after the first, with its batch */
    uint32_t again = layer == 1 || layer == 5 ? before : 0;
    float k[7][4] = {{0}};
    State s;
    int part = ListPart(PART_RSX);

    before = 0;
    if (state_get(ctx, &s)) {
        vu0_layer(layer, consts, k);
        before = vu_draw(PROG_VU0, ctx, &s, vertices, count, layer == 4, consts, 24, k, again);
        between_draw(layer, ctx, &s, sCopy != NULL ? Interp_Name(vertices, count) : 0, vertices);
    }
    ListPart(part);
}

/* The same for vertices that are in place (gs_vu1.c GsVu1_Mesh). */
void GsGpu_DrawMesh(int layer, int ctx, uint32_t first, uint32_t count, const float *consts) {
    float k[7][4] = {{0}};
    State s;
    int i, part = ListPart(PART_RSX), prog = layer < 0 ? PROG_VU4 : PROG_VU0;

    sStage = layer < 0;
    i = state_get(ctx, &s);
    sStage = 0;
    if (i) {
        if (layer >= 0) {
            vu0_layer(layer, consts, k);
        } else {
            for (i = 0; i < 4; i++) {
                k[4][i] = 1.0f / 128.0f;
            }
        }
        vu_state(prog, ctx, &s, consts, layer < 0 ? 4 : 24, k);
        rsxDrawVertexArray(sCtx, GCM_TYPE_TRIANGLE_STRIP, 2 * VU_VERTS + first, count);
        between_draw(layer < 0 ? INTERP_STAGE : layer, ctx, &s, first, NULL);
        sStatDraws[prog]++;
        gListCount[COUNT_DRAWS]++;
    }
    ListPart(part);
}

float *GsGpu_MeshRoom(uint32_t count, uint32_t *first) {
    *first = sMeshUsed;
    return sMeshUsed + count <= MESH_VERTS ? (float *)(sVuVerts + 2 * VU_VERTS + sMeshUsed) : NULL;
}

void GsGpu_MeshKeep(uint32_t count) {
    sMeshUsed += count;
}

void GsGpu_MeshReset(void) {
    Port_Ps3VideoFinish(); /* the RSX may still be reading them */
    rsxInvalidateVertexCache(sCtx); /* and has the last ones in its cache */
    sMeshUsed = 0;
    if (sCopy != NULL) { /* their places were their names */
        Interp_Begin(0);
    }
}

/* A fighter's shadow on the stage: the page with its silhouette as a texture. */
void GsGpu_DrawVu6(int ctx, const float *vertices, uint32_t count, const float *consts) {
    static float v[256][12];
    float k[7][4] = {{0}};
    State s;
    uint32_t i;
    int part = ListPart(PART_RSX);

    if (count > 256 || !state_get(ctx, &s)) {
        ListPart(part);
        return;
    }
    for (i = 0; i < count; i++) { /* position and flag, (normal), colour, (what the program makes) */
        memcpy(v[i], vertices + i * 16, 16);
        memcpy(v[i] + 4, vertices + i * 16 + 8, 16);
    }
    for (i = 0; i < 4; i++) {
        k[4][i] = 1.0f / 128.0f;
    }
    vu_draw(PROG_VU6, ctx, &s, v[0], count, 1, consts, 17, k, 0);
    between_draw(INTERP_SHADOW, ctx, &s, sCopy != NULL ? Interp_Name(v[0], count) : 0, NULL);
    ListPart(part);
}

static const uint8_t kSmoothWeight[4] = {43, 70, 15, 64}; /* of 128: smooth.fp's in_col */

static void smooth_state(State *s) {
    s->fp = FP_SMOOTH;
    s->tex = sSurf[AT_PIC].off;
    s->texdim = (uint32_t)sSurf[AT_PIC].tw << 16 | sSurf[AT_PIC].th;
    s->texmode |= 1;
    s->func[0] = 1.0f / sSurf[AT_PIC].tw;
    s->func[1] = 1.0f / sSurf[AT_PIC].th;
    s->func[2] = 1.0f / 16.0f;
    s->func[3] = 4.0f;
}

/* smooth_edges: the finished picture with its edges smoothed, pixel for pixel, in the copy that the outline needs no more. */
static int picture_smooth(void) {
    State s = plain_state(sSurf[AT_IDS].tw, lines(AT_IDS));
    float move = large(AT_IDS) ? 0.0f : 7.0f / 16.0f, x = move / PIC_W, y = move / sSurf[AT_PIC].rows; /* pass_begin's, taken back */

    sSurf[AT_IDS].ok = 0;
    if (sGsUsed + 12 > GS_VERTS) {
        return 0;
    }
    s.at = AT_IDS;
    smooth_state(&s);
    section(SEC_SCALE);
    surface(AT_IDS);
    gs_state(&s, PIC_W, PIC_H);
    gs_rect(0.0f, 0.0f, PIC_W, PIC_H, 0.0f, kSmoothWeight, x, y, 1.0f + x, (float)PIC_H / sSurf[AT_PIC].rows + y);
    return 1;
}

/* The picture as it is, enlarged into the display's next buffer, which is the target from here on. 0: there is none. */
static int out_begin(void) {
    static const uint8_t one[4] = {0x80, 0x80, 0x80, 0x80};
    uint32_t pitch, from;
    State s;
    int none, whole = 0;

    surface(AT_PIC);
    from = AT_PIC;
    if (sOptions & RSX_SMOOTH) { /* (a picture of the display's size, as it goes there: a pass less) */
        uint32_t r[4];
        Port_Ps3VideoPictureRect(&r[0], &r[1], &r[2], &r[3]);
        whole = sSurf[AT_PIC].tw == r[2] && lines(AT_PIC) == r[3];
        from = !whole && picture_smooth() ? AT_IDS : AT_PIC;
    }
    run_flush();
    if ((uint32_t)(sCtx->current - sCmdStart) > sStatCmd) {
        sStatCmd = (uint32_t)(sCtx->current - sCmdStart);
    }
    gListCount[COUNT_WORDS] += (uint32_t)(sCtx->current - sCmdStart);
    section(SEC_IDLE); /* (in the stretch: the times are those of the last to write them, the picture between) */
    sStretch[0][1] = sCtx->current;
    sLastOut = sSurf[AT_OUT].off;
    sOuts = 0;
    rsxFlushBuffer(sCtx); /* the RSX draws the picture while this waits for the display */
    ListPart(PART_WAIT);
    none = Port_Ps3VideoBeginRsx(&sSurf[AT_OUT].off, &pitch, &sOut[0], &sOut[1], NULL) != 0;
    ListPart(PART_RSX);
    if (none) {
        return 0;
    }
    sCmdStart = sStretch[1][0] = sCtx->current;
    Port_Ps3VideoPictureRect(&sOut[2], &sOut[3], &sOut[4], &sOut[5]);
    section(SEC_SCALE);
    surface(AT_OUT); /* (the picture is written before it is read) */
    rsxSetScissor(sCtx, 0, 0, (u16)sOut[0], (u16)sOut[1]);
    rsxSetStencilMask(sCtx, 1);
    rsxSetClearDepthStencil(sCtx, 0);
    rsxClearSurface(sCtx, (sOptions & RSX_CLEAR) ? GCM_CLEAR_Z | GCM_CLEAR_S : GCM_CLEAR_S); /* (the whole word, or a part that has to be read) */
    known(-1, 0);
    sAlphaLeft = 0;
    s = plain_state(sOut[0], sOut[1]);
    s.at = AT_OUT;
    s.tex = sSurf[from].off;
    s.texdim = (uint32_t)sSurf[AT_PIC].tw << 16 | sSurf[AT_PIC].th;
    s.texmode |= 1;
    if (whole) {
        smooth_state(&s);
    }
    gs_state(&s, PIC_W, PIC_H);
    gs_rect(0.0f, 0.0f, PIC_W, PIC_H, 0.0f, whole ? kSmoothWeight : one, 0.0f, 0.0f, 1.0f, (float)PIC_H / sSurf[AT_PIC].rows);
    return 1;
}

/* What the picture has at one of its three sizes: the GS's, or as many lines as MID_H or BIG_H, up to the display's, in the
   shape it is shown in. */
static void size_of(int size, uint32_t *tw, uint32_t *th) {
    uint32_t r[4];

    *tw = PIC_W;
    *th = PIC_ROWS;
    if (size > 0) {
        uint32_t w = size > 1 ? BIG_W : MID_W, h = size > 1 ? BIG_H : MID_H;

        Port_Ps3VideoPictureRect(&r[0], &r[1], &r[2], &r[3]);
        *th = r[3] < h ? r[3] : h;
        *tw = r[2] * *th / r[3];
        *tw = (*tw < w ? *tw : w) & ~15u; /* a pitch the RSX takes */
    }
}

/* The picture's size from the next frame on. What was in it is lost, so not while a cut fades. */
static void scene_size(int between) {
    static AutoSize own;
    static uint64_t rsxWas;
    static uint32_t stepsWas;
    static int now, part; /* test_chip_part=N: as if the RSX took one part in N; RPCS3's is too slow to see the sizes change */
    static int turn = -1, turns; /* test_size_turn=N: another size every N steps */
    uint64_t waitNs, rsxNs;
    uint32_t tw, th, steps, i;
    int size = gRsx3dHeight <= PIC_H ? 0 : gRsx3dHeight <= MID_H ? 1 : 2;

    Port_Ps3VideoTimes(&waitNs, &rsxNs, &steps);
    if (gRsx3dHeight == 0 && steps != stepsWas) {
        uint32_t us = (uint32_t)((rsxNs - rsxWas) / 1000u / (steps - stepsWas));
        if (sCopy != NULL && !between) { /* as if it had the picture between (port/tests/ps3video: 28 to 30 ms for the two hold the 60) */
            us *= 2;
        }
        part = part != 0 ? part : Port_Setting("test_chip_part", 1);
        size = Auto_Step(&own, sysGetSystemTime(), us / (uint32_t)part);
    } else if (gRsx3dHeight == 0) {
        size = own.size;
    }
    if (turn < 0) {
        turn = Port_Setting("test_size_turn", 0);
    }
    if (turn > 0) {
        static const uint8_t order[6] = {0, 1, 2, 0, 2, 1};
        size = order[turns++ / turn % 6];
    }
    rsxWas = rsxNs;
    stepsWas = steps;
    gRsx3dSteps[now]++;
    size = sSizeOff[size][0] != 0 ? size : 0;
    size_of(size, &tw, &th);
    if (sFade || (size == now && tw == sSurf[AT_PIC].tw && th == sSurf[AT_PIC].th)) {
        return;
    }
    now = size;
    for (i = 0; i < 3; i++) {
        uint32_t at = i == 0 ? AT_PIC : i == 1 ? AT_IDS : AT_SNAP;
        sSurf[at].rows = size > 0 ? PIC_H : PIC_ROWS;
        sSurf[at].tw = (uint16_t)tw;
        sSurf[at].th = (uint16_t)th;
        sSurf[at].off = sSizeOff[size][i];
        sSurf[at].ok = at == AT_PIC;
    }
    sDepthOff = sSizeOff[size][3];
    gRsx3dSize[0] = tw;
    if (gRsx3dHeight == 0) {
        Port_DiagSize(gRsx3dSize[1], lines(AT_PIC), own.was, own.times);
    }
    gRsx3dSize[1] = lines(AT_PIC);
    sFresh = 1;
}

/* What is wanted of RSX_* comes into force, between two pictures. In tiles go what is drawn into at the display's size and the
   scene's, where the RSX takes its pitch; the work pages are small and left as they are. */
static void options(void) {
    int want = gRsxOptions, change = want ^ sOptions, on = want & RSX_TILE;
    int r;
    uint32_t mid, big, th, wide;

    size_of(1, &mid, &th);
    size_of(2, &big, &th);
    wide = sOut[0] << 16 | big; /* (the display's is 0 until the first picture is shown) */

    if (sFade || (change == 0 && (!on || sTiled == wide))) {
        return;
    }
    if ((change & RSX_TILE) || (on && sTiled != wide)) {
        Port_Ps3VideoFinish();
        r = Port_Ps3VideoTileScreens(on);
        r |= Port_Ps3VideoTile(VIDEO_TILE_SCREENS, sOutDepthOff, sOut[0] * 4 * sOut[1], on ? sOut[0] * 4 : 0, 2);
        r |= Port_Ps3VideoTile(VIDEO_TILE_SCREENS + 1, sSizeOff[0][0], 3 * PIC_PITCH * PIC_ROWS, on ? PIC_PITCH : 0, 0);
        r |= Port_Ps3VideoTile(VIDEO_TILE_SCREENS + 2, sSizeOff[0][3], PIC_PITCH * PIC_ROWS, on ? PIC_PITCH : 0, 2);
        r |= Port_Ps3VideoTile(VIDEO_TILE_SCREENS + 3, sSizeOff[1][0], 3 * MID_SIZE, on && mid == MID_W && sSizeOff[1][0] != 0 ? MID_W * 4 : 0, 0);
        r |= Port_Ps3VideoTile(VIDEO_TILE_SCREENS + 4, sSizeOff[1][3], MID_SIZE, on && mid == MID_W && sSizeOff[1][0] != 0 ? MID_W * 4 : 0, 2);
        r |= Port_Ps3VideoTile(VIDEO_TILE_SCREENS + 5, sSizeOff[2][0], 3 * BIG_SIZE, on && big == BIG_W && sSizeOff[2][0] != 0 ? BIG_W * 4 : 0, 0);
        r |= Port_Ps3VideoTile(VIDEO_TILE_SCREENS + 6, sSizeOff[2][3], BIG_SIZE, on && big == BIG_W && sSizeOff[2][0] != 0 ? BIG_W * 4 : 0, 2);
        gRsxRefused = r != 0 ? RSX_TILE : 0;
        sFresh = 1; /* what was in them is lost */
        sSurf[AT_OUT].ok = sSurf[AT_IDS].ok = sSurf[AT_SNAP].ok = 0;
    }
    sTiled = wide;
    sOptions = want;
    sStateGen++;
}

/* The marker before the fight's HUD (gs_core.c menu_marker). It and all that follows in a frame, the pause, the text,
   the fades, is 2D that asks for nothing under it but the colour and the alpha it has written itself. */
void GsGpu_HudBegins(void) {
    static int sharp = -1; /* hud_720p=0: the HUD is drawn in the picture and enlarged with it */
    int part = ListPart(PART_RSX);

    if (sharp < 0) {
        sharp = Port_Setting("hud_720p", 1);
    }
    if (sharp && !sHud && gRsx3dPair == 0) {
        run_flush();
        take_back(&sAlphaIdle, GCM_CLEAR_A); /* nothing is left to look at them */
        take_back(&sBitIdle, GCM_CLEAR_S);
        sHud = out_begin();
        sStateGen++;
    }
    ListPart(part);
}

/* The picture between this step and the last one, where there can be one. Its buffer; 0: none. */
static uint32_t between(void) {
    uint32_t scene = (uint32_t)(sStretch[0][1] - sStretch[0][0]), over = (uint32_t)(sStretch[1][1] - sStretch[1][0]), off, i;
    const float offset[2] = {(float)(sPicOffset & 0xFFFF) / 16.0f, (float)((sPicOffset >> 32) & 0xFFFF) / 16.0f};

    if ((scene + over + 1) * 4 > VIDEO_SPARE_SIZE || sOuts > 4 || !Port_Ps3VideoBetween(&off)) {
        return 0;
    }
    memcpy(sCopy, sStretch[0][0], scene * 4);
    if (!Interp_Blend(sStretch[0][0], sCopy, offset)) {
        Port_Ps3VideoBetween(NULL);
        return 0;
    }
    memcpy(sCopy + scene, sStretch[1][0], over * 4);
    for (i = 0; i < sOuts; i++) {
        sCopy[scene + (uint32_t)(sOutAt[i] - sStretch[1][0])] = off;
    }
    sCopy[scene + over] = 0x20000; /* rsxSetReturnCommand's */
    rsxSetWaitForIdle(sCtx); /* the picture was read for the display's buffer, and is drawn into again */
    rsxSetCallCommand(sCtx, sCopyOff);
    gListCount[COUNT_BETWEEN]++;
    return off;
}

static void panel_quad(int x, int y, int w, int h, int u, int v, int tw, int th, unsigned rgba) {
    uint8_t c[4];
    int i;

    for (i = 0; i < 4; i++) { /* 0x80 is one */
        c[i] = (uint8_t)(((rgba >> (24 - 8 * i) & 0xFF) * 128 + 127) / 255);
    }
    if (sGsUsed + 12 <= GS_VERTS) {
        gs_rect((float)x, (float)y, (float)(x + w), (float)(y + h), 0.0f, c, (float)u / PANEL_W, (float)v / PANEL_H, (float)(u + tw) / PANEL_W, (float)(v + th) / PANEL_H);
    }
}

static void panel(void) {
    State s = plain_state(sOut[0], sOut[1]);

    s.at = AT_OUT;
    s.blend = blend_key(0x44, 1);
    s.tex = sWhiteOff + 128;
    s.texdim = PANEL_W << 16 | PANEL_H;
    s.texmode |= 1;
    s.func[0] = 1.0f;
    s.func[2] = 0.0f;
    gs_state(&s, 1280.0f, 720.0f);
    Panel_Draw(panel_quad);
}

/* fps60 as the panel wants it, between two pictures. */
static void fps60(void) {
    if (gPanelFps60 != (sCopy != NULL)) {
        gPanelFps60 = Port_Ps3VideoFps60(gPanelFps60 && sCopyRoom != NULL);
        sCopy = gPanelFps60 ? sCopyRoom : NULL;
        if (sCopy != NULL) {
            Interp_Init(sInterp);
        }
    }
}

/* A frame's last list has been walked. */
static void frame_end(unsigned frame) {
    uint32_t mid = 0;
    int part = ListPart(PART_RSX), wanted;

    if (!sHud && !out_begin()) {
        ListPart(part);
        return;
    }
    if (!gPanelPhoto) { /* (it is of what the panel is in front of) */
        panel();
    }
    run_flush();
    sStretch[1][1] = sCtx->current;
    wanted = Port_Ps3VideoTestWantsFrame();
    if (sCopy != NULL) {
        ListPart(PART_BETWEEN);
        mid = between();
        ListPart(PART_RSX);
    }
    if (wanted && mid != 0) { /* the last step's picture, the one between, and this one */
        Port_Ps3VideoTestDumpRsx(sLastOut, sOut[0] * 4, sOut[0], sOut[1]);
        Port_Ps3VideoTestDumpRsx(mid, sOut[0] * 4, sOut[0], sOut[1]);
        Port_Ps3VideoTestDumpRsx(sSurf[AT_OUT].off, sOut[0] * 4, sOut[0], sOut[1]);
    } else if (wanted) {
        if (sHud) {
            Port_Ps3VideoTestDumpRsx(sSurf[AT_OUT].off, sOut[0] * 4, sOut[0], sOut[1]);
        } else {
            Port_Ps3VideoTestDumpRsx(sSurf[AT_PIC].off, sSurf[AT_PIC].tw * 4u, sSurf[AT_PIC].tw, lines(AT_PIC));
        }
    }
    if (gPanelPhoto) {
        gPanelPhoto = 0;
        Port_DiagPhoto(Port_Ps3VideoPhoto(sSurf[AT_OUT].off, sOut[0] * 4, sOut[0], sOut[1]));
    }
    Port_Ps3VideoEndRsx();
    Panel_Picture(1 + (mid != 0));
    sSurf[AT_OUT].ok = sHud;
    sHud = 0;
    section_end();
    gGs2dPresented = 1;
    sPass = 0;
    gListCount[COUNT_VERTS] += sVuUsed + sGsUsed;
    if (sStatVerts < sVuUsed) {
        sStatVerts = sVuUsed;
    }
    if (++sStatFrames % 60 == 0 && Port_Setting("test_fps_log", 0)) {
        int i;
        fprintf(stderr, "bt3: rsx3d: frame %u: draws gs %u vu0 %u vu4 %u vu6 %u, at most %u VU vertices and %u KB of commands, skipped",
                frame, sStatDraws[PROG_GS] / 60, sStatDraws[PROG_VU0] / 60, sStatDraws[PROG_VU4] / 60, sStatDraws[PROG_VU6] / 60, sStatVerts, sStatCmd / 256);
        for (i = 0; i < SKIPS; i++) {
            fprintf(stderr, " %s %u", kSkip[i], sStatSkip[i] / 60);
        }
        fprintf(stderr, "; textures: %u new, %u Ktexels, %u thrown out\n", sStatNew, sStatTexels >> 10, sStatEvicted);
        fflush(stderr);
        sStatNew = sStatTexels = sStatEvicted = 0;
        memset(sStatDraws, 0, sizeof(sStatDraws));
        memset(sStatSkip, 0, sizeof(sStatSkip));
    }
    sVuUsed = sGsUsed = sTables = 0;
    sEdge = 0;
    sHalf ^= 1;
    sFrames++;
    sStateGen++;
    scene_size(mid != 0);
    options();
    fps60();
    sFade = sKeyed = 0;
    ListPart(part);
}

/* A quad a quarter of a step under a whole depth: what the RSX's depth buffer makes of fractions. */
static void measure_depth(void) {
    static const uint32_t n[3] = {0x1000, 0x123456, 0x7FFFFF};
    static const uint8_t c[4] = {0x80, 0x80, 0x80, 0x80};
    State s = plain_state(PIC_W, PIC_H);
    uint32_t got[3], i;

    s.zwrite = 1;
    sFresh = 1;
    pass_picture();
    gs_state(&s, PIC_W, PIC_H);
    for (i = 0; i < 3; i++) {
        gs_rect(32.0f * i, 0.0f, 32.0f * i + 32.0f, 32.0f, (float)(((double)n[i] + 0.75) / 16777215.0), c, 0.0f, 0.0f, 0.0f, 0.0f);
    }
    run_flush();
    Port_Ps3VideoFinish();
    for (i = 0; i < 3; i++) {
        got[i] = sDepth[16 * PIC_W + 32 * i + 16]; /* 0 in RPCS3, which keeps it to itself unless told to write it */
    }
    sBias = got[0] >> 8 == n[0] + 1 ? -0.5f : 0.0f;
    fprintf(stderr, "bt3: rsx3d: depth %x.75 %x.75 %x.75 stored as %08x %08x %08x, picture %08x: bias %d/2\n",
            n[0], n[1], n[2], got[0], got[1], got[2], sPic[16 * PIC_W + 16], sBias < 0.0f ? -1 : 0);
    fflush(stderr);
    sPass = 0;
    sGsUsed = 0;
}

/* What every picture is drawn with and is written once, at the start: is it still there? 0, or what is not (ps3diag.c). */
unsigned GsGpu_Broken(void) {
    unsigned bad = 0, i;
    uint32_t size;
    void *code;

    if (sWhite == NULL) {
        return 0;
    }
    bad |= *(const volatile uint32_t *)sWhite != 0x80808080u;
    for (i = 0; i < FPS; i++) {
        rsxFragmentProgramGetUCode((const rsxFragmentProgram *)kFp[i], &code, &size);
        bad |= (unsigned)(memcmp(sFpCode + i * 1024, code, size) != 0) << (i + 1);
    }
    return bad;
}

int GsGpu_Init(void) {
    uint32_t size, i;
    void *code, *fp, *work, *outDepth, *big;
    uint32_t *white, off;

    if (!Port_Setting("rsx3d", 1) || (sCtx = Port_Ps3VideoContext()) == NULL) {
        return 0;
    }
    sPic = rsxMemalign(VIDEO_TILE_ALIGN, 3 * PIC_PITCH * PIC_ROWS); /* and its two copies */
    sDepth = rsxMemalign(VIDEO_TILE_ALIGN, PIC_PITCH * PIC_ROWS);
    white = rsxMemalign(128, 128 + PANEL_W * PANEL_H * 4); /* and the panel's letters */
    fp = rsxMemalign(128, FPS * 1024);
    work = rsxMemalign(128, BIG_SIZE / 2 + (256 * 256 + 128 * 128 + 2 * 64 * 64) * 4);
    sTable = rsxMemalign(128, 2 * TABLES * 1024);
    sVuVerts = rsxMemalign(128, (2 * VU_VERTS + MESH_VERTS) * sizeof(VuVtx));
    sGsVerts = rsxMemalign(128, 2 * GS_VERTS * sizeof(GsVtx));
    sPool = rsxMemalign(128, TEX_POOL);
    outDepth = rsxMemalign(VIDEO_TILE_ALIGN, 128 * VIDEO_TILE_ALIGN); /* 1920 x 1080, the largest mode ps3video.c sets */
    if (outDepth == NULL || rsxAddressToOffset(outDepth, &sOutDepthOff) != 0 || sPool == NULL || rsxAddressToOffset(sPool, &sPoolOff) != 0 || sPic == NULL || sDepth == NULL || white == NULL || fp == NULL || work == NULL || sTable == NULL || sVuVerts == NULL || sGsVerts == NULL ||
        rsxAddressToOffset(sPic, &sSizeOff[0][0]) != 0 || rsxAddressToOffset(sDepth, &sDepthOff) != 0 ||
        rsxAddressToOffset(white, &sWhiteOff) != 0 || rsxAddressToOffset(fp, &sFpOff[0]) != 0 ||
        rsxAddressToOffset(work, &off) != 0 || rsxAddressToOffset(sTable, &sTableOff) != 0 ||
        rsxAddressToOffset(sVuVerts, &sVuOff) != 0 || rsxAddressToOffset(sGsVerts, &sGsOff) != 0) {
        fprintf(stderr, "bt3: rsx3d: no video memory; the software draws the fights\n");
        return 0;
    }
    for (i = 0; i < FPS; i++) {
        rsxFragmentProgramGetUCode((const rsxFragmentProgram *)kFp[i], &code, &size);
        sFpOff[i] = sFpOff[0] + i * 1024;
        memcpy((uint8_t *)fp + i * 1024, code, size);
    }
    sSurf[AT_PIC].off = sSurf[AT_SMALL].off = sSizeOff[0][0]; /* (they are not both used) */
    sSurf[AT_IDS].off = sSizeOff[0][0] + PIC_PITCH * PIC_ROWS;
    sSurf[AT_SNAP].off = sSizeOff[0][0] + 2 * PIC_PITCH * PIC_ROWS;
    sNoDepthOff = off;
    off += BIG_SIZE / 2;
    for (i = AT_150; i < AT_IDS; i++) {
        sSurf[i].off = off;
        off += sSurf[i].w * 4u * sSurf[i].rows;
    }
    sSizeOff[0][1] = sSurf[AT_IDS].off;
    sSizeOff[0][2] = sSurf[AT_SNAP].off;
    sSizeOff[0][3] = sDepthOff;
    sSurf[AT_LOW].off = sSizeOff[0][1]; /* (a large picture's copies are elsewhere) */
    sSurf[AT_LOWZ].off = sDepthOff;
    gRsx3dHeight = Port_Setting("scene_height", PIC_H);
    if ((big = rsxMemalign(VIDEO_TILE_ALIGN, 4 * BIG_SIZE)) != NULL &&
        rsxAddressToOffset(big, &off) == 0) {
        for (i = 0; i < 4; i++) {
            sSizeOff[2][i] = off + i * BIG_SIZE;
        }
    }
    if ((big = rsxMemalign(VIDEO_TILE_ALIGN, 4 * MID_SIZE)) != NULL && rsxAddressToOffset(big, &off) == 0) {
        for (i = 0; i < 4; i++) {
            sSizeOff[1][i] = off + i * MID_SIZE;
        }
    }
    white[0] = 0x80808080u; /* 1.0 as in GS memory: a colour alone is written as it is */
    sWhite = white;
    sFpCode = fp;
    Panel_Texture(white + 32);
    for (i = 0; i < PROGS; i++) {
        rsxVertexProgramGetUCode((const rsxVertexProgram *)kProg[i], &sProgCode[i], &size);
    }
    measure_depth();
    scene_size(0);
    sInterp = malloc(Interp_MemorySize());
    sCopyRoom = sInterp != NULL ? Port_Ps3VideoSpare(&sCopyOff) : NULL;
    Panel_Init();
    sScratch = memalign(128, SCRATCH * 4);
    gRsxOptions = (Port_Setting("rsx_tile", 1) ? RSX_TILE : 0) |
                  (Port_Setting("rsx_swizzle", 1) ? RSX_SWIZZLE : 0) | (Port_Setting("rsx_clear", 1) ? RSX_CLEAR : 0) | (Port_Setting("rsx_short", 1) ? RSX_SHORT : 0) | (Port_Setting("rsx_halves", 1) ? RSX_HALVES : 0) | (Port_Setting("rsx_low", 1) ? RSX_LOW : 0) |
                  (Port_Setting("smooth_edges", 0) ? RSX_SMOOTH : 0);
    sReady = 1;
    return 1;
}

/* gs_core.c, at the end of a frame: whether the next one, whose clear comes before its list, is drawn here. */
int Gs_Rsx3dNext(void) {
    static Gs2dBackend ours = {"rsx3d", NULL, NULL, NULL, frame_end, NULL, NULL, NULL, NULL};
    static Gs2dBackend *menus;
    static int every = -1; /* test_rsx3d_pair=N: one frame in N is drawn twice and kept, by the software and then here */
    static unsigned frames, film; /* film: frames left to the software, more than one of a film stays on the screen */
    int on;

    film = gGsFbUploads != 0 ? 8 : film > 0 ? film - 1 : 0;
    gGsFbUploads = 0;
    on = sReady && film == 0;
    if (every < 0) {
        every = Port_Setting("test_rsx3d_pair", 0);
    }
    if (gRsx3dPair != 0) {
        gRsx3dPair = (gRsx3dPair + 1) % 3;
    } else if (on && every > 0 && ++frames % (unsigned)every == 0) {
        gRsx3dPair = 1;
    }
    on = gRsx3dPair == 0 ? on : gRsx3dPair == 2;
    if (on && !sOn) {
        menus = gGs2d;
        gGs2d = &ours;
        gGs2dFrameClaimed = 0;
        sFresh = 1;
    } else if (!on && sOn) {
        gGs2d = menus;
        sSurf[AT_SNAP].ok = sSurf[AT_OUT].ok = 0; /* the software's frames are read back out of the PS2's memory */
    }
    sOn = on;
    return on;
}
