/*
 * Graphics Synthesizer, reference implementation in software.
 *
 * The game's drawing code runs unchanged and produces what it produced on the PS2: one DMA chain per frame on the
 * VIF1 channel, carrying GIF packets (register writes, primitives, texture uploads) for the GS and data for the
 * VU1 vertex programs. This file interprets the chain and draws the GS part into an ordinary RGBA image:
 *     DMA chain  ->  VIF1 commands  ->  GIF packets  ->  GS registers and vertices  ->  rasteriser.
 * It is the readable, dependency-free reference: screenshots for tests, and the specification by example for the
 * GPU renderer, which will take over from the "GS registers and vertices" stage.
 *
 * Not here yet: the VU1 vertex programs (3D models: their data is skipped), reading the frame buffer back as a
 * texture, mip-mapping, fog, dithering, bilinear filtering.
 * GS memory is emulated with its real layout (4 MB, pages / blocks / columns per pixel format): the game uploads
 * 4-bit and 8-bit textures as 32-bit images whose bytes are already arranged for the indexed formats, and it
 * draws into memory that it later uses as a texture, so uploads, textures, palettes and frame buffers must all
 * address the same memory the same way.
 *
 * Compiled with the host's float unit (this is not simulation code). BT3_GS=1 (or any value) enables the
 * software rasteriser; BT3_GS=gpu sends the primitives to the GPU back end (gs_gpu.c) and opens a window.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#if defined(PORT_PS3)
/* (the pipeline's include path has the newlib headers only; LV2's prototype is this one) */
extern long long sysGetSystemTime(void);
#endif
#include "gs_internal.h"
#include "gs_2d.h"
#include "sys/gfx.h"
#include "../port_addr.h"
#if defined(PORT_PS3)
/* This file is compiled for the float unit; port_libm.h's functions take a float in an integer register. */
#undef sqrtf
#undef __builtin_sqrtf
#define sqrtf __builtin_sqrtf
#endif

/* DMA tags carry native PPU pointers on PS3. These live in the ELF image/BSS
   window, which overlaps the synthetic PS2 GS/low-memory address windows used
   by Port_Ptr. Keep DMA pointers direct; translate guest-only addresses. */
static const void *gs_dma_ptr(uint32_t addr) {
#if defined(PORT_PS3)
    if (addr >= 0x10000000u && addr < 0x20000000u)
        return (const void *)(uintptr_t)addr;
#endif
    return Port_Ptr(addr);
}

#define SURF_W 1024
#define SURF_H 1024

/* ------------------------------------------------------------------------------------------------ GS state */

typedef struct Target {
    uint32_t fbp;
    uint32_t *z;    /* depth, one word per pixel (kept outside GS memory) */
    unsigned drawn; /* pixels written since the last frame end */
#if defined(PORT_PS3)
    uint32_t gen;   /* gGsPageGen of its page when it was last drawn: another number, something was uploaded there */
#endif
} Target;

GsState gGs;
Gs2dBackend *gGs2d; /* the accelerated 2D backend, or NULL for the software reference */
int gGs2dPresented; /* the backend has presented this frame; skip the software present */
int gGs2dFrameClaimed; /* the previous frame was a fully claimed menu frame (N2: the native path owns its uploads) */
uint32_t gGsPageGen[512];
#if defined(PORT_PS3)
uint32_t gGsUploads; /* bumped whenever one of those is */
#endif
static uint64_t gGsPageHash[512]; /* what each page holds, as far as the uploads have written it */

static uint64_t page_mix(uint64_t h, uint64_t v) {
    v ^= v >> 33;
    v *= 0xFF51AFD7ED558CCDull;
    v ^= v >> 33;
    return h ^ v;
}
unsigned gGsFbUploads; /* bit 0 / 1: pixels were uploaded into display buffer 0 / 0x70 since the back end last looked */
unsigned gGsFrame;
/* test_blend: diagnostic for the menu's 8-pixel blend. 0 = auto (the vector path only where the GS
   destination is 16-byte aligned), 1 = scalar, 2 = force the vector path (reproduces the odd-scanline
   banding on hardware). Set from bt3_settings.txt in main_ps3.c; remove before delivery. */
int gsBlendMode;
#define gs gGs
#define Vertex GsVertex
#define sFrame gGsFrame
static int sGpu; /* 1: the GPU back end draws (BT3_GS=gpu), 0: the software rasteriser below */

/* The 2D backend's frame brackets: the reference path does nothing here. */
static void gs2d_frame_begin(void) {
    gGs2dPresented = 0;
    if (gGs2d != NULL && gGs2d->frame_begin != NULL) {
        gGs2d->frame_begin(sFrame);
    }
}
static void gs2d_frame_end(void) {
    if (gGs2d != NULL && gGs2d->frame_end != NULL) {
        gGs2d->frame_end(sFrame);
    }
}

static int sFinish;   /* the current transfer carried the display list's GS_FINISH */
static unsigned sLists; /* display lists (transfers ending in GS_FINISH) seen so far */

void Gs_Ps3InitState(void) {
    gGs.frame[0] = GS_SET_FRAME(GFX_FBP_A, GFX_FBW, 0, 0);
    gGs.frame[1] = GS_SET_FRAME(GFX_FBP_B, GFX_FBW, 0, 0);
    gGs.xyoffset[0] = GS_SET_XYOFFSET(GFX_OFX, GFX_OFY);
    gGs.xyoffset[1] = GS_SET_XYOFFSET(GFX_OFX, GFX_OFY);
    gGs.scissor[0] = GS_SET_SCISSOR(0, GFX_WIDTH - 1, 0, GFX_HEIGHT - 1);
    gGs.scissor[1] = GS_SET_SCISSOR(0, GFX_WIDTH - 1, 0, GFX_HEIGHT - 1);
    gGs.zbuf[0] = GS_SET_ZBUF(GFX_ZBP, GS_PSMZ24, 0);
    gGs.zbuf[1] = GS_SET_ZBUF(GFX_ZBP, GS_PSMZ24, 0);
    gGs.test[0] = 0x50000;
    gGs.test[1] = 0x50000;
    gGs.alpha[0] = 0;
    gGs.alpha[1] = 0;
    gGs.primRaw = 0;
    gGs.rgbaq = 0x80808080;
    /* Phase 1A: the decoded mirrors start from the same register values. */
    Gs_DecodePrim(gGs.prim, &gGs.primd);
    Gs_DecodeTex0(gGs.tex0[0], &gGs.tex0d[0]);
    Gs_DecodeTex0(gGs.tex0[1], &gGs.tex0d[1]);
    Gs_DecodeTex1(gGs.tex1[0], &gGs.tex1d[0]);
    Gs_DecodeTex1(gGs.tex1[1], &gGs.tex1d[1]);
    Gs_DecodeAlpha(gGs.alpha[0], &gGs.alphad[0]);
    Gs_DecodeAlpha(gGs.alpha[1], &gGs.alphad[1]);
    Gs_DecodeFrame(gGs.frame[0], &gGs.framed[0]);
    Gs_DecodeFrame(gGs.frame[1], &gGs.framed[1]);
    Gs_DecodeScissor(gGs.scissor[0], &gGs.scissord[0]);
    Gs_DecodeScissor(gGs.scissor[1], &gGs.scissord[1]);
    Gs_DecodeTest(gGs.test[0], &gGs.testd[0]);
    Gs_DecodeTest(gGs.test[1], &gGs.testd[1]);
    Gs_DecodeZbuf(gGs.zbuf[0], &gGs.zbufd[0]);
    Gs_DecodeZbuf(gGs.zbuf[1], &gGs.zbufd[1]);
    fprintf(stderr, "bt3: Gs_Ps3InitState xyoff=%016llx frame=%016llx\n",
            (unsigned long long)gGs.xyoffset[0], (unsigned long long)gGs.frame[0]);
    fflush(stderr);
}

static Target sTargets[16];
static int sTargetCount;
static unsigned sMissingTex;
static unsigned sPix[5]; /* per frame: outside scissor, failed alpha test, failed depth test, colour written, depth written */
static int sDrawFrom;       /* BT3_GS_FROM=<frame>: draw only from this frame on (the reference is slow) */
static int sProbeX = -1, sProbeY = -1;
static int sDumpFrame = -1; /* BT3_GS_DUMP=<frame>: list that frame's primitives */
static unsigned sStat[8]; /* per frame: DMA tags, VIF codes, DIRECT quadwords, GIF tags, register writes, vertices, image quadwords, unknown VIF */
static unsigned sTriTested, sTriPassed; /* pixels the triangle walk looked at / kept */
/* Temporary PS3 profiling: what the menu frames ask the rasteriser to do. */
static unsigned sProfTex[4], sProfBlend, sProfDepth, sProfAlpha, sProfMask, sProfPrims, sProfSprites;
static unsigned sProfTarget[16];
static unsigned sProfDepthFunc[4], sProfDepthWrite;
static unsigned sFastTri, sSlowTri; /* triangles the fast path drew / had to leave to the general one */
static unsigned sFastSpr, sSlowSpr; /* the same for sprites */
static unsigned sFastMiss[16];      /* why the fast path refused: frame, depth, zformat, alpha test, texture, blend, texcache */
static uint64_t sSlowTest, sSlowAlpha, sSlowZbuf, sSlowFrame, sSlowPrim, sSlowTex0, sSlowClamp;
static uint64_t sSlow2Test, sSlow2Alpha, sSlow2Zbuf, sSlow2Frame, sSlow2Prim, sSlow2Tex0, sSlow2Clamp;
static uint64_t sProfTest, sProfAlphaReg, sProfZbuf, sProfFrame, sProfPrim0, sProfTex0, sProfClamp;
static uint64_t sTriTest, sTriAlpha, sTriZbuf, sTriFrame, sTriPrim, sTriTex0, sTriClamp;
static uint64_t sProfRasterNs, sProfWalkNs, sProfStoreNs, sProfPresentNs, sProfDecodeNs;
static uint64_t sProfBeginNs, sProfGpuListNs; /* temporary: walk phases */
static unsigned sProfWalkCalls;
static uint64_t sProfTriNs, sProfSprNs; /* the raster's two fast paths, to see which one to attack */
static uint64_t sProfSpanNs, sProfSprSpanNs; /* their row loops (spans + span setup), against the totals */
static uint64_t sProfFillNs; /* draw_sprite_fill's row loop: the menus' full-screen fills */
static unsigned sMenuPathPix[5], sMenuPathSpans[5]; /* menu_span_blend_fast: pixels and spans per loop */
static uint64_t sProfMspNs[5];      /* menu_span_blend_fast: the five loops' own time */
static int32_t sMspDu[5][4];        /* the u steps (16.16 texels) each loop saw, by pixels */
static unsigned sMspDuPix[5][4];
/* The menu triangles the fast spans take, and those their state almost fits (to see what keeps them out). */
static uint32_t sMenuTri, sMenuPix, sMenuNear, sMenuNearCol;
static unsigned sGifIters, sGifPacked, sGifReglist, sGifImage, sGifNop; /* the GIF parser's work */
static unsigned sFastTexDecodes, sFastTexPals, sFastTexHits, sFastTexTexels, sFastTexStale, sFastTexFresh; /* textures decoded into the fast path's cache, palettes re-read, and index-buffer hits */
static unsigned sFastTexReject[5]; /* why fasttex_get refused a texture: psm, palette, size, frame pages, depth pages */
static unsigned sUpCalls, sUpHits, sUpNew, sUpChanged, sUpGen;
static int sUpDbgDone;
/* the dumps' file names (local `name`), numbered */
#if defined(PORT_PS3)
#include "ps3_config.h"
#include "ps3parts.h"
#define UPDUMP_NAME(fmt, n) snprintf(name, sizeof name, "%s" fmt, Port_WritePath(""), n)
#else
#define UPDUMP_NAME(fmt, n) snprintf(name, sizeof name, fmt, n)
#endif
static int sUpDumpN;             /* large uploads dumped since arming */
static int sUpDumpArmed;
static int sUpDumpAfter;
static int sTexDumpN, sTexDumpLeft; /* texture decodes dumped since arming */
static int sTexDumpArmed;
static uint32_t sTexDumpFrame;    /* the one frame whose decodes are dumped */
static int sDecodeSerial;        /* every decoded texture's number, so a primitive can name its texture */
static unsigned sCurPrim;        /* the primitive being drawn, numbered like the dump's "prim #" lines */
static uint8_t sTexPic[1024u * 1024u]; /* (a decoded picture as RGBA, for the dump) */
static uint32_t sUpDumpDbp, sUpDumpDbw, sUpDumpPsm, sUpDumpTx, sUpDumpTy, sUpDumpTw, sUpDumpTh;

#if defined(PORT_PS3)
/* Per-frame diagnostics write to the HDD synchronously on a console, so a bench run keeps them
   off: test_perf_log=1 turns the frame/PROF dumps back on for development. */
static int perf_log_on(void) {
    static int on = -1;

    if (on < 0) {
        extern int Port_Setting(const char *name, int def);

        on = Port_Setting("test_perf_log", 0) != 0;
    }
    return on;
}
#else
static int perf_log_on(void) {
    return 0;
}
#endif

/* Writes a VRAM rectangle as RGBA bytes in the source's own byte order, so it can be compared with the
   bytes the game gave the upload. */
static uint32_t vram_rw(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, int write, uint32_t v);
static void up_dump_rgba(const char *name, uint32_t dbp, uint32_t dbw, uint32_t dpsm,
                         uint32_t tx, uint32_t ty, uint32_t tw, uint32_t th) {
    FILE *f = fopen(name, "wb");
    uint32_t yy, xx;

    if (f == NULL) {
        return;
    }
    for (yy = 0; yy < th; yy++) {
        for (xx = 0; xx < tw; xx++) {
            uint32_t c = vram_rw(dbp, dbw, dpsm, tx + xx, ty + yy, 0, 0);
            uint8_t b[4];

            b[0] = (uint8_t)(c & 0xFF);
            b[1] = (uint8_t)((c >> 8) & 0xFF);
            b[2] = (uint8_t)((c >> 16) & 0xFF);
            b[3] = (uint8_t)((c >> 24) & 0xFF);
            fwrite(b, 1, 4, f);
        }
    }
    fclose(f);
}
static uint64_t sUpBytes, sUpHitBytes; /* uploads and the ones skipped as unchanged */
static uint64_t sUpBytesFmt[4]; /* upload bytes by destination format: 4, 8, 16, 32 bits */
static unsigned sUpBigCount; static uint64_t sUpBigBytes; /* uploads of 64 KB and more (a streamed picture?) */
static uint64_t now_ns(void);

/* ---- GS local memory: 4 MB. A buffer pointer counts 256-byte blocks, a buffer width counts 64 pixels. Where a
   pixel lives depends on its format: pages of 32 blocks, blocks in a format-specific order inside the page,
   "columns" inside the block. The tables are the hardware's; the two indexed ones are generated from their first
   column (odd columns exchange the two halves of every group of eight). ---- */
static uint32_t sVram[1 << 20] __attribute__((aligned(64)));
static const uint8_t kBlock32[4][8] = {{0, 1, 4, 5, 16, 17, 20, 21}, {2, 3, 6, 7, 18, 19, 22, 23}, {8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
static const uint8_t kBlock16[8][4] = {{0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15}, {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
static const uint8_t kBlock16S[8][4] = {{0, 2, 16, 18}, {1, 3, 17, 19}, {8, 10, 24, 26}, {9, 11, 25, 27}, {4, 6, 20, 22}, {5, 7, 21, 23}, {12, 14, 28, 30}, {13, 15, 29, 31}};
static const uint8_t kCol32[8][8] = {{0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15}, {16, 17, 20, 21, 24, 25, 28, 29}, {18, 19, 22, 23, 26, 27, 30, 31},
                                     {32, 33, 36, 37, 40, 41, 44, 45}, {34, 35, 38, 39, 42, 43, 46, 47}, {48, 49, 52, 53, 56, 57, 60, 61}, {50, 51, 54, 55, 58, 59, 62, 63}};
static const uint8_t kCol16[8][16] = {
    {0, 2, 8, 10, 16, 18, 24, 26, 1, 3, 9, 11, 17, 19, 25, 27}, {4, 6, 12, 14, 20, 22, 28, 30, 5, 7, 13, 15, 21, 23, 29, 31},
    {32, 34, 40, 42, 48, 50, 56, 58, 33, 35, 41, 43, 49, 51, 57, 59}, {36, 38, 44, 46, 52, 54, 60, 62, 37, 39, 45, 47, 53, 55, 61, 63},
    {64, 66, 72, 74, 80, 82, 88, 90, 65, 67, 73, 75, 81, 83, 89, 91}, {68, 70, 76, 78, 84, 86, 92, 94, 69, 71, 77, 79, 85, 87, 93, 95},
    {96, 98, 104, 106, 112, 114, 120, 122, 97, 99, 105, 107, 113, 115, 121, 123}, {100, 102, 108, 110, 116, 118, 124, 126, 101, 103, 109, 111, 117, 119, 125, 127}};
static const uint8_t kCol8First[4][16] = {{0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54}, {8, 12, 24, 28, 40, 44, 56, 60, 10, 14, 26, 30, 42, 46, 58, 62},
                                          {33, 37, 49, 53, 1, 5, 17, 21, 35, 39, 51, 55, 3, 7, 19, 23}, {41, 45, 57, 61, 9, 13, 25, 29, 43, 47, 59, 63, 11, 15, 27, 31}};
static const uint8_t kCol4First[4][32] = {
    {0, 8, 32, 40, 64, 72, 96, 104, 2, 10, 34, 42, 66, 74, 98, 106, 4, 12, 36, 44, 68, 76, 100, 108, 6, 14, 38, 46, 70, 78, 102, 110},
    {16, 24, 48, 56, 80, 88, 112, 120, 18, 26, 50, 58, 82, 90, 114, 122, 20, 28, 52, 60, 84, 92, 116, 124, 22, 30, 54, 62, 86, 94, 118, 126},
    {65, 73, 97, 105, 1, 9, 33, 41, 67, 75, 99, 107, 3, 11, 35, 43, 69, 77, 101, 109, 5, 13, 37, 45, 71, 79, 103, 111, 7, 15, 39, 47},
    {81, 89, 113, 121, 17, 25, 49, 57, 83, 91, 115, 123, 19, 27, 51, 59, 85, 93, 117, 125, 21, 29, 53, 61, 87, 95, 119, 127, 23, 31, 55, 63}};
static uint8_t sCol8[16][16];
static uint16_t sCol4[16][32];

/* For the uploads: where the pixel (x, y) lies inside its page, as an index of pixels of its own size. A page is
   64 x 32 pixels of 32 bits, 64 x 64 of 16, 128 x 64 of 8, 128 x 128 of 4; the page's own number comes on top. */
static uint16_t sIn32[32][64], sIn16[2][64][64], sIn8[64][128], sIn4[128][128];

/* The fast 32-bit rasteriser's address inside one page: the block (whose order in a page differs for the depth
   formats) and the column, for x within 64 pixels of the page. The page term ((x >> 6) << 11) is added by the
   caller. */
static uint16_t sOff32[32][64], sOff32Z[32][64];
static int sOff8Bad; /* the eight-pixel group pattern check (should be 0) */

static void tables_init(void) {
    int y, x;
    for (y = 0; y < 128; y++) {
        for (x = 0; x < 128; x++) {
            if (y < 32 && x < 64) {
                sIn32[y][x] = (uint16_t)((kBlock32[(y >> 3) & 3][(x >> 3) & 7] << 6) + kCol32[y & 7][x & 7]);
            }
            if (y < 64 && x < 64) {
                sIn16[0][y][x] = (uint16_t)((kBlock16[(y >> 3) & 7][(x >> 4) & 3] << 7) + kCol16[y & 7][x & 15]);
                sIn16[1][y][x] = (uint16_t)((kBlock16S[(y >> 3) & 7][(x >> 4) & 3] << 7) + kCol16[y & 7][x & 15]);
            }
        }
    }
    for (y = 0; y < 16; y++) {
        int col = y >> 2;
        for (x = 0; x < 16; x++) {
            int sx = (col & 1) ? (x ^ 4) : x;
            sCol8[y][x] = (uint8_t)(kCol8First[y & 3][sx] + col * 64);
        }
        for (x = 0; x < 32; x++) {
            int sx = (col & 1) ? (x ^ 4) : x;
            sCol4[y][x] = (uint16_t)(kCol4First[y & 3][sx] + col * 128);
        }
    }
    for (y = 0; y < 128; y++) { /* (after the two tables above, which these use) */
        for (x = 0; x < 128; x++) {
            if (y < 64) {
                sIn8[y][x] = (uint16_t)((kBlock32[(y >> 4) & 3][(x >> 4) & 7] << 8) + sCol8[y & 15][x & 15]);
            }
            sIn4[y][x] = (uint16_t)((kBlock16[(y >> 4) & 7][(x >> 5) & 3] << 9) + sCol4[y & 15][x & 31]);
        }
    }
    for (y = 0; y < 32; y++) {
        for (x = 0; x < 64; x++) {
            uint32_t blk = kBlock32[(y >> 3) & 3][(x >> 3) & 7], col = kCol32[y & 7][x & 7];
            sOff32[y][x] = (uint16_t)((blk << 6) + col);
            sOff32Z[y][x] = (uint16_t)(((blk ^ 0x18) << 6) + col);
        }
    }
    {
        static const uint8_t pat8[8] = {0, 1, 4, 5, 8, 9, 12, 13};
        int by, bx, bad = 0;

        for (by = 0; by < 32; by++) {
            for (bx = 0; bx < 64; bx++) {
                if (sOff32[by][bx] != (uint16_t)(sOff32[by][bx & ~7] + pat8[bx & 7])) {
                    bad++;
                }
            }
        }
        sOff8Bad = bad;
    }
}

typedef unsigned char v16u8 __attribute__((vector_size(16)));
typedef unsigned short v8u16 __attribute__((vector_size(16)));
typedef uint32_t v4u __attribute__((vector_size(16)));
typedef uint64_t v2u64 __attribute__((vector_size(16)));
typedef int v4s __attribute__((vector_size(16)));

#if defined(PORT_PS3)
/* ---- The uploads while the RSX draws (sGpu). A step sends some 2 MB of textures, several to one address in turn, and
   GS memory is only read where the RSX meets a texture or a palette it has not seen. So an upload is only noted, by the
   256-byte block: the bytes are put in place when something reads them (blk_fetch) and, for the blocks still waiting
   when the list ends and its data is the game's to change, there (up_settle), if they are not the ones in place.
   What tells one content from another is a block's identity, 128 bits made out of its bytes, wherever they lie. ---- */
static struct { uint32_t src, stride; } sBlkNew[0x4000]; /* the address of the block's first row (0: it is in place) and
                                                            the bytes from one to the next; bit 0: sBlkNewId is known */
static v4u sBlkNewId[0x4000], sBlkId[0x4000]; /* of the bytes to come, of those in place; zero: not known */
static uint8_t sPageNew[512];                 /* some block of the page was noted in this list */
/* The menus send one picture several times in a list, between others at the same place. A page that one upload filled is
   told by where its first byte came from, and summed once a list: until the list ends the bytes there stay the same. */
static uint32_t sUpList = 1;                                 /* the number of the list */
static struct { uint32_t src, stride, list; } sPageFrom[512]; /* (it holds while `list` is the present one) */
static struct { uint32_t src, stride, list, hash; v4u id[32]; } sPageSum[1024];
static int sUpInList; /* the GIF data being read is the list's own, which stays as it is until the list's end */

/* The block's 64 words as they are, or will be, in GS memory. */
static inline void blk_load(uint32_t blk, v4u b[16]) {
    uint32_t i;

    if (sBlkNew[blk].src != 0) { /* 8 x 8 pixels, the PS2's bytes: two rows of two pixels make 16 bytes (kCol32) */
        uint32_t stride = sBlkNew[blk].stride & ~1u;
        const uint8_t *p = (const uint8_t *)(uintptr_t)sBlkNew[blk].src;

        for (i = 0; i < 16; i += 4, p += 2 * stride) {
            v16u8 a0 = *(const v16u8 *)p, a1 = *(const v16u8 *)(p + 16);
            v16u8 b0 = *(const v16u8 *)(p + stride), b1 = *(const v16u8 *)(p + stride + 16);
#define UP_PAIR(a, b, x) (v4u)__builtin_shufflevector(a, b, (x) + 3, (x) + 2, (x) + 1, (x), (x) + 7, (x) + 6, (x) + 5, (x) + 4, \
                                                      (x) + 19, (x) + 18, (x) + 17, (x) + 16, (x) + 23, (x) + 22, (x) + 21, (x) + 20)
            b[i] = UP_PAIR(a0, b0, 0);
            b[i + 1] = UP_PAIR(a0, b0, 8);
            b[i + 2] = UP_PAIR(a1, b1, 0);
            b[i + 3] = UP_PAIR(a1, b1, 8);
#undef UP_PAIR
        }
    } else {
        const v4u *in = (const v4u *)&sVram[blk * 64];

        for (i = 0; i < 16; i++) {
            b[i] = in[i];
        }
    }
}

#define V4U(a, b, c, d) ((v4u){a, b, c, d})
#define UP_ROL(v, n) ((v) << V4U(n, n, n, n) | (v) >> V4U(32 - (n), 32 - (n), 32 - (n), 32 - (n)))
/* One step of the sum: two halves of a state, so that no two changes of the input cancel each other out in both. */
#define UP_MIX(a, c, v) ((a) += (v), (c) ^= (a), (c) = UP_ROL(c, 11), (a) += (c))
#define UP_SUM(a, c) ((a) ^ __builtin_shufflevector(c, c, 1, 2, 3, 0))

/* Sums without the 64-bit multiplications of the hashes below, 15 cycles each on the PPU and one at a time. */
static v4u blk_id(uint32_t blk) {
    int waits = sBlkNew[blk].src != 0;
    v4u *id = waits ? &sBlkNewId[blk] : &sBlkId[blk], b[16], a[4], c[4], sum;
    uint32_t i;

    if (waits ? (sBlkNew[blk].stride & 1) != 0 : *(const uint32_t *)id != 0) {
        return *id;
    }
    blk_load(blk, b);
    for (i = 0; i < 4; i++) { /* four side by side: the unit takes four cycles for each */
        a[i] = V4U(0x9E3779B9u, 0x7F4A7C15u, 0xC2B2AE3Du, 0x27D4EB4Fu) + i * 0x165667B1u;
        c[i] = V4U(0x85EBCA77u, 0xD6E8FEB8u, 0x6659FD93u, 0x589965CCu);
    }
    for (i = 0; i < 16; i += 4) {
        UP_MIX(a[0], c[0], b[i]);
        UP_MIX(a[1], c[1], b[i + 1]);
        UP_MIX(a[2], c[2], b[i + 2]);
        UP_MIX(a[3], c[3], b[i + 3]);
    }
    for (i = 1; i < 4; i++) {
        UP_MIX(a[0], c[0], a[i]);
        UP_MIX(a[0], c[0], c[i]);
    }
    sum = UP_SUM(a[0], c[0]) | V4U(1, 0, 0, 0);
    *id = sum;
    sBlkNew[blk].stride |= (uint32_t)waits;
    return sum;
}

/* The block's bytes in place, before something reads or changes them. */
static void blk_fetch(uint32_t blk) {
    if (sBlkNew[blk].src != 0) {
        v4u b[16], *out = (v4u *)&sVram[blk * 64];
        uint32_t i;

        blk_load(blk, b);
        for (i = 0; i < 16; i++) {
            out[i] = b[i];
        }
        sBlkId[blk] = (sBlkNew[blk].stride & 1) != 0 ? sBlkNewId[blk] : V4U(0, 0, 0, 0);
        sBlkNew[blk].src = 0;
    }
}

static void blk_change(uint32_t blk) {
    blk_fetch(blk);
    sBlkId[blk] = V4U(0, 0, 0, 0);
    sPageFrom[blk / 32].list = 0;
}

/* The rows of the blocks to come after `blk` on their way into the cache: the PPU does not read ahead by itself. */
static inline void blk_ahead(uint32_t blk) {
    if (sBlkNew[blk].src != 0) {
        const uint8_t *p = (const uint8_t *)(uintptr_t)sBlkNew[blk].src;
        uint32_t stride = sBlkNew[blk].stride & ~1u, i;

        for (i = 0; i < 8; i++, p += stride) {
            __builtin_prefetch(p);
        }
    }
}

static void up_settle(void) {
    uint32_t page, blk;

    sUpList++;
    for (page = 0; page < 512; page++) {
        if (sPageNew[page]) {
            sPageNew[page] = 0;
            for (blk = page * 32; blk < page * 32 + 32; blk++) {
                if ((blk & 31) < 24) {
                    blk_ahead(blk + 8);
                }
                if (sBlkNew[blk].src != 0) {
                    v4u id = blk_id(blk);

                    if (__builtin_altivec_vcmpequw_p(2 /* all of it */, (v4s)id, (v4s)sBlkId[blk])) {
                        sBlkNew[blk].src = 0;
                    } else {
                        blk_fetch(blk);
                    }
                }
            }
        }
    }
}

/* A few blocks' identities in 32 bits. */
uint32_t Gs_BlocksHash(uint32_t blk, uint32_t count) {
    v4u a = V4U(0x9E3779B9u, 0x7F4A7C15u, 0xC2B2AE3Du, 0x27D4EB4Fu), c = a;
    uint32_t w[4] __attribute__((aligned(16))), i;

    for (i = 0; i < count; i++) {
        if (i + 8 < count) {
            blk_ahead((blk + i + 8) & 0x3FFF);
        }
        UP_MIX(a, c, blk_id((blk + i) & 0x3FFF));
    }
    UP_MIX(a, c, a);
    *(v4u *)(void *)w = UP_SUM(a, c);
    return ((w[0] * 0x9E3779B1u ^ w[1]) * 0x85EBCA77u ^ w[2]) * 0xC2B2AE3Du ^ w[3];
}

static uint32_t page_sum(uint32_t page) {
    uint32_t src = sPageFrom[page].src, stride = sPageFrom[page].stride, slot = (src * 2654435761u) >> 22, blk, i;

    if (sPageFrom[page].list != sUpList) {
        return Gs_BlocksHash(page * 32, 32);
    }
    if (sPageSum[slot].list == sUpList && sPageSum[slot].src == src && sPageSum[slot].stride == stride) {
        for (i = 0; i < 32; i++) { /* (up_settle asks for them) */
            blk = page * 32 + i;
            sBlkNewId[blk] = sPageSum[slot].id[i];
            sBlkNew[blk].stride |= 1;
        }
        return sPageSum[slot].hash;
    }
    sPageSum[slot].hash = Gs_BlocksHash(page * 32, 32);
    for (i = 0; i < 32; i++) {
        sPageSum[slot].id[i] = blk_id(page * 32 + i);
    }
    sPageSum[slot].src = src;
    sPageSum[slot].stride = stride;
    sPageSum[slot].list = sUpList;
    return sPageSum[slot].hash;
}
#define BLK_USE(w, write) if (write) { blk_change((uint32_t)((w) - sVram) / 64); } else { blk_fetch((uint32_t)((w) - sVram) / 64); }

/* What a DMA block holds, from its tag's last two words on: a sum, which any one change alters, and a sum of those sums,
   for the order. */
uint32_t Gs_BlockSum(const uint32_t *w, uint32_t words) {
    const v4u *v = (const v4u *)(const void *)(w + 2);
    v4u a = V4U(w[0], w[1], words, 0), c = a;
    uint32_t n = (words - 2) / 4, i, s[4] __attribute__((aligned(16)));

    for (i = 0; i < n; i++) {
        if ((i & 7) == 0) {
            __builtin_prefetch(v + i + 32);
        }
        a += v[i];
        c += a;
    }
    *(v4u *)(void *)s = a ^ (c << V4U(11, 11, 11, 11) | c >> V4U(21, 21, 21, 21));
    return ((s[0] * 0x9E3779B1u ^ s[1]) * 0x85EBCA77u ^ s[2]) * 0xC2B2AE3Du ^ s[3];
}
#else
#define BLK_USE(w, write)
#endif

/* Reads (write = 0) or writes the pixel (x, y) of a buffer at bp, width bw, format psm. Value: the stored bits. */
static uint32_t vram_rw(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, int write, uint32_t v) {
    uint32_t a, *w;

    uint32_t zx = 0; /* the depth formats (0x30..0x3A) are the colour formats with the blocks of a page in another order */

    if (bw == 0) {
        bw = 1;
    }
    if ((psm & 0x30) == 0x30) {
        zx = 0x18;
        psm &= 0x0F;
    }
    switch (psm) {
    case 0x02: case 0x0A: /* 16 bits */
        a = ((bp + ((y >> 1) & ~0x1Fu) * bw + ((x >> 1) & ~0x1Fu) +
              ((psm == 0x0A ? kBlock16S : kBlock16)[(y >> 3) & 7][(x >> 4) & 3] ^ zx)) << 7) + kCol16[y & 7][x & 15];
        w = &sVram[(a >> 1) & 0xFFFFF];
        BLK_USE(w, write);
        if (write) { *w = (*w & ~(0xFFFFu << ((a & 1) * 16))) | (v & 0xFFFF) << ((a & 1) * 16); return 0; }
        return (*w >> ((a & 1) * 16)) & 0xFFFF;
    case 0x13: /* 8 bits */
        a = ((bp + ((y >> 1) & ~0x1Fu) * (bw >> 1) + ((x >> 2) & ~0x1Fu) + kBlock32[(y >> 4) & 3][(x >> 4) & 7]) << 8) + sCol8[y & 15][x & 15];
        w = &sVram[(a >> 2) & 0xFFFFF];
        BLK_USE(w, write);
        if (write) { *w = (*w & ~(0xFFu << ((a & 3) * 8))) | (v & 0xFF) << ((a & 3) * 8); return 0; }
        return (*w >> ((a & 3) * 8)) & 0xFF;
    case 0x14: /* 4 bits */
        a = ((bp + ((y >> 2) & ~0x1Fu) * (bw >> 1) + ((x >> 2) & ~0x1Fu) + kBlock16[(y >> 4) & 7][(x >> 5) & 3]) << 9) + sCol4[y & 15][x & 31];
        w = &sVram[(a >> 3) & 0xFFFFF];
        BLK_USE(w, write);
        if (write) { *w = (*w & ~(0xFu << ((a & 7) * 4))) | (v & 0xF) << ((a & 7) * 4); return 0; }
        return (*w >> ((a & 7) * 4)) & 0xF;
    default: /* 32 bits, and the formats that live inside a 32-bit pixel */
        a = ((bp + (y & ~0x1Fu) * bw + ((x >> 1) & ~0x1Fu) + (kBlock32[(y >> 3) & 3][(x >> 3) & 7] ^ zx)) << 6) + kCol32[y & 7][x & 7];
        w = &sVram[a & 0xFFFFF];
        BLK_USE(w, write);
        switch (psm) {
        case 0x01: if (write) { *w = (*w & 0xFF000000u) | (v & 0xFFFFFF); return 0; } return *w & 0xFFFFFF;
        case 0x1B: if (write) { *w = (*w & 0x00FFFFFFu) | v << 24; return 0; } return *w >> 24;
        case 0x24: if (write) { *w = (*w & 0xF0FFFFFFu) | (v & 15) << 24; return 0; } return (*w >> 24) & 15;
        case 0x2C: if (write) { *w = (*w & 0x0FFFFFFFu) | (v & 15) << 28; return 0; } return *w >> 28;
        default: if (write) { *w = v; return 0; } return *w;
        }
    }
}

const uint8_t *Gs_BlockPtr(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y) {
    uint32_t bn;

    if (bw == 0) {
        bw = 1;
    }
    if (psm == 0x13) {
        bn = bp + ((y >> 1) & ~0x1Fu) * (bw >> 1) + ((x >> 2) & ~0x1Fu) + kBlock32[(y >> 4) & 3][(x >> 4) & 7];
    } else if (psm == 0x14) {
        bn = bp + ((y >> 2) & ~0x1Fu) * (bw >> 1) + ((x >> 2) & ~0x1Fu) + kBlock16[(y >> 4) & 7][(x >> 5) & 3];
    } else {
        bn = bp + (y & ~0x1Fu) * bw + ((x >> 1) & ~0x1Fu) + kBlock32[(y >> 3) & 3][(x >> 3) & 7];
    }
    return (const uint8_t *)sVram + ((bn & 0x3FFF) << 8);
}

/* The emulated GS as the game left it: its memory and registers. A snapshot of the game's state (gs/state.c) does
   not hold these, and a game put back to an earlier moment would find the textures of whatever ran in between in
   GS memory (it only uploads a menu's textures when the menu is loaded). Kept when the game switches to an
   online session, brought back when it returns. */
static struct { uint32_t *vram; GsState gs; uint32_t gen[512]; int valid; } sKept;

static uint32_t sMoved;

void Gs_StateKeep(void) {
    extern void GsVu1_StateKeep(int restore); /* gs_vu1.c: the vertex unit's memory and programs */
    Gs_RenderIdle(); /* (GS memory and registers are the render thread's while it runs a list) */
    if (sKept.vram == NULL) {
        sKept.vram = malloc(sizeof(sVram));
    }
    memcpy(sKept.vram, sVram, sizeof(sVram));
    sKept.gs = gGs;
    memcpy(sKept.gen, gGsPageGen, sizeof(sKept.gen));
    sKept.valid = 1;
    GsVu1_StateKeep(0);
}

void Gs_StateBack(void) {
    extern void GsVu1_StateKeep(int restore);
    int i;
    Gs_RenderIdle();
    if (!sKept.valid) {
        return;
    }
    memcpy(sVram, sKept.vram, sizeof(sVram));
#if defined(PORT_PS3)
    memset(sBlkId, 0, sizeof(sBlkId));
#endif
    gGs = sKept.gs;
    /* The pages' upload generations as they were, all moved on by one amount that no page has had: nothing
       decoded from the pages in between is taken for them. A page that was never uploaded to stays at 0, which
       is how the frame buffers are told from texture memory (the rectangle case of the drawing code: with every
       page moved, a full-screen pass went into GS memory instead of the picture, which came back darker). */
    sMoved += 0x01000000u;
    for (i = 0; i < 512; i++) {
        gGsPageGen[i] = sKept.gen[i] != 0 ? sKept.gen[i] + sMoved : 0;
    }
#if defined(PORT_PS3)
    gGsUploads++;
#endif
    GsVu1_StateKeep(1);
    if (sGpu) {
        extern void GsGpu_PagesMoved(uint32_t delta); /* gs_gpu.c */
        GsGpu_PagesMoved(0x01000000u);
    }
}

uint32_t Gs_VramRead(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y) {
    return vram_rw(bp, bw, psm, x, y, 0, 0);
}

#if defined(PORT_PS3)
/* An indexed texture through its palette, 16 rows of a block (256 bytes) at a time. 0: another format. */
int Gs_DecodeIndexed(uint32_t tbp, uint32_t tbw, uint32_t psm, uint32_t tw, uint32_t th, const uint32_t *palette, uint32_t *out, uint32_t pitch) {
    uint32_t cw = psm == 0x14 ? 32 : 16, x, y, r, c, w = tw < cw ? tw : cw, h = th < 16 ? th : 16;

    if (psm != 0x13 && psm != 0x14) {
        return 0;
    }
    tbw = (tbw != 0 ? tbw : 1) >> 1;
    for (y = 0; y < th; y += 16) {
        for (x = 0; x < tw; x += cw) {
            uint32_t page = psm == 0x14 ? (y >> 7) * tbw : (y >> 6) * tbw;
            uint32_t blk = (tbp + (page + (x >> 7)) * 32 + (psm == 0x14 ? kBlock16[(y >> 4) & 7][(x >> 5) & 3] : kBlock32[(y >> 4) & 3][(x >> 4) & 7])) & 0x3FFF;
            const uint8_t *b = (const uint8_t *)&sVram[blk * 64];
            uint32_t *d = (uint32_t *)((uint8_t *)out + y * pitch) + x;

            blk_fetch(blk);
            for (r = 0; r < h; r++, d = (uint32_t *)((uint8_t *)d + pitch)) {
                if (psm == 0x13) {
                    for (c = 0; c < w; c++) {
                        d[c] = palette[b[sCol8[r][c] ^ 3]]; /* (a word's lowest byte is its last here) */
                    }
                } else {
                    for (c = 0; c < w; c++) {
                        uint32_t at = sCol4[r][c];
                        d[c] = palette[(b[(at >> 1) ^ 3] >> ((at & 1) * 4)) & 15];
                    }
                }
            }
        }
    }
    return 1;
}
#endif

/* A hash of one 8 KB page of GS memory, recomputed only after an upload touched the page. The GPU back end keys
   its texture cache on these, so a texture the game uploads again unchanged (it streams the stage's textures to
   one address many times per frame) is recognised instead of decoded again. */
uint32_t Gs_PageHash(uint32_t page) {
    static uint32_t hash[512], seen[512];
    static uint8_t valid[512];
    uint32_t h = 2166136261u, i;
    const uint32_t *w;

    page &= 511;
    if (valid[page] && seen[page] == gGsPageGen[page]) {
        return hash[page];
    }
#if defined(PORT_PS3)
    {
        int part = ListPart(PART_HASH);
        h = page_sum(page);
        ListPart(part);
    }
#else
    w = &sVram[page * 2048];
    {   /* four independent 64-bit lanes (the processor runs them side by side), folded at the end */
        uint64_t l[4] = {0x9E3779B97F4A7C15ull, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull}, q;
#ifdef __SIZEOF_INT128__
        /* 16 bytes per multiplication (the two halves of the 128-bit product folded together): twice the pace
           of the loop below. The game sends several megabytes of textures to the same addresses in every frame
           of a fight, and all of it is hashed; this was 7% of a frame. */
        static const uint64_t kMul[4] = {0xA0761D6478BD642Full, 0xE7037ED1A0B428DBull, 0x8EBC6AF09C88C6E3ull, 0x589965CC75374CC3ull};
        for (i = 0; i < 2048; i += 16) {
            uint32_t j;
            for (j = 0; j < 4; j++) {
                uint64_t b;
                unsigned __int128 m;
                memcpy(&q, &w[i + j * 4], 8);
                memcpy(&b, &w[i + j * 4 + 2], 8);
                m = (unsigned __int128)(l[j] ^ q) * (kMul[j] ^ b);
                l[j] = (uint64_t)m ^ (uint64_t)(m >> 64) ^ q; /* (^ q: a zero factor does not lose the lane) */
            }
        }
#else
        for (i = 0; i < 2048; i += 8) {
            uint32_t j;
            for (j = 0; j < 4; j++) {
                memcpy(&q, &w[i + j * 2], 8);
                l[j] = (l[j] ^ q) * 0x9FB21C651E98DF25ull;
                l[j] ^= l[j] >> 32;
            }
        }
#endif
        q = (l[0] ^ (l[1] << 13 | l[1] >> 51) ^ (l[2] << 29 | l[2] >> 35) ^ (l[3] << 47 | l[3] >> 17)) * 0x9FB21C651E98DF25ull;
        h = (uint32_t)(q ^ q >> 32);
    }
#endif
    hash[page] = h;
    seen[page] = gGsPageGen[page];
    valid[page] = 1;
    return h;
}

static Target *target_get(uint32_t fbp) {
    int i;
    for (i = 0; i < sTargetCount; i++) {
        if (sTargets[i].fbp == fbp) {
            return &sTargets[i];
        }
    }
    if (sTargetCount == 16) {
        return &sTargets[0];
    }
    sTargets[sTargetCount].fbp = fbp;
    sTargets[sTargetCount].z = calloc(SURF_W * SURF_H, 4);
    return &sTargets[sTargetCount++];
}

/* ------------------------------------------------------------------------------------------------ textures */

int Gs_PsmBits(uint32_t psm) {
    if ((psm & 0x30) == 0x30) {
        psm &= 0x0F; /* a depth buffer read as a texture: 32, 24 or 16 bits like the colour formats */
    }
    switch (psm) {
    case 0x00: return 32;
    case 0x01: return 24;
    case 0x02: case 0x0A: return 16;
    case 0x13: case 0x1B: return 8;
    case 0x14: case 0x24: case 0x2C: return 4;
    default: return 32;
    }
}

/* A stored colour of format psm as R, G, B, A (TEXA supplies alpha where the format has none or one bit). */
uint32_t Gs_Expand(uint32_t c, uint32_t psm) {
    uint32_t ta0 = gs.texa & 0xFF, ta1 = (gs.texa >> 32) & 0xFF, aem = (gs.texa >> 15) & 1;

    if ((psm & 0x30) == 0x30) {
        psm &= 0x0F;
    }

    if (psm == 0x00) {
        return c;
    }
    if (psm == 0x01) {
        c &= 0xFFFFFF;
        return c | ((aem && c == 0 ? 0 : ta0) << 24);
    }
    {
        uint32_t r = (c & 31) << 3, g = ((c >> 5) & 31) << 3, b = ((c >> 10) & 31) << 3;
        uint32_t a = (c & 0x8000) ? ta1 : (aem && (c & 0x7FFF) == 0 ? 0 : ta0);
        return r | g << 8 | b << 16 | a << 24;
    }
}

static uint32_t texel(int ctx, int u, int v) {
    uint64_t t0 = gs.tex0[ctx], cl = gs.clamp[ctx];
    uint32_t tbp = t0 & 0x3FFF, tbw = (t0 >> 14) & 0x3F, psm = (t0 >> 20) & 0x3F, tw = 1u << ((t0 >> 26) & 15), th = 1u << ((t0 >> 30) & 15);
    uint32_t cbp = (t0 >> 37) & 0x3FFF, cpsm = (t0 >> 51) & 15, csa = (t0 >> 56) & 31;
    uint32_t wms = cl & 3, wmt = (cl >> 2) & 3;
    int minu = (cl >> 4) & 0x3FF, maxu = (cl >> 14) & 0x3FF, minv = (cl >> 24) & 0x3FF, maxv = (cl >> 34) & 0x3FF;
    uint32_t c;

    if (wms == 0) { u &= (int)tw - 1; } else if (wms == 1) { u = u < 0 ? 0 : u >= (int)tw ? (int)tw - 1 : u; }
    else if (wms == 2) { u = u < minu ? minu : u > maxu ? maxu : u; } else { u = (u & minu) | maxu; }
    if (wmt == 0) { v &= (int)th - 1; } else if (wmt == 1) { v = v < 0 ? 0 : v >= (int)th ? (int)th - 1 : v; }
    else if (wmt == 2) { v = v < minv ? minv : v > maxv ? maxv : v; } else { v = (v & minv) | maxv; }
    c = vram_rw(tbp, tbw, psm, (uint32_t)u, (uint32_t)v, 0, 0);
    if (Gs_PsmBits(psm) > 8) {
        return Gs_Expand(c, psm);
    }
    /* Palette (CSM1): a 16-colour palette is an 8 x 2 block at CBP, a 256-colour one 16 x 16 read in the GS's order.
       CSA only moves a 16-colour palette inside the GS's internal buffer, not in memory. */
    (void)csa;
    if (Gs_PsmBits(psm) == 8) {
        c = (c & 0xE7) | ((c & 8) << 1) | ((c & 0x10) >> 1);
        return Gs_Expand(vram_rw(cbp, 1, cpsm, c & 15, c >> 4, 0, 0), cpsm);
    }
    return Gs_Expand(vram_rw(cbp, 1, cpsm, c & 7, c >> 3, 0, 0), cpsm);
}

/* ---- The fast menu path's texture cache.
   The menus are drawn from a handful of 8-bit paletted textures that are uploaded once and then sampled for every
   pixel of the screen. Sampling them through texel() costs two vram_rw() calls a pixel (one for the index, one for
   the palette entry, each with the format's address arithmetic); here the indices are decoded once into a linear
   array and the palette into 256 RGBA words, so a sample is one array read and one palette read. The cache is keyed
   on the texture's registers and on the upload generations of the pages it lives in (a texture uploaded again
   unchanged is decoded again only if its pages really changed). */
#define FASTTEX_SLOTS 64
#define FASTTEX_POOL_SIZE (4u * 1024u * 1024u)
typedef struct {
    int valid;
    int opaque; /* every used palette entry has alpha 0x80: the blend is a plain copy */
    int alpha_hi; /* some palette entry's alpha is above 0x80: the blend can leave 0..255 and saturates */
    int alpha_none; /* every used palette entry is fully transparent: nothing is ever written */
    uint32_t tbp, tbw, psm, tw, th, cbp, cpsm, twlog;
    uint64_t clamp, texa;
    uint64_t idxGen; /* the texture pages' content: the decoded indices are valid while it is the same */
    uint64_t palGen; /* the palette pages': a change only re-reads the 256 entries, not the indices */
    uint32_t serial; /* the decode's number, so a draw can name its texture in the dump */
    uint8_t *idx;
    uint16_t *rowmin, *rowmax; /* per row: the first and last texel that is not fully transparent (lo > hi: none) */
    uint32_t bufOff, bufSize;
    uint32_t pal[256];
    uint32_t bl[256]; /* the blend's constants per entry: Cs * As >> 7 per channel, and 128 - As in the top byte
                         (As above 1.0 keeps the entry's colour there; see fasttex_palette) */
} FastTex;
static FastTex sFastTex[FASTTEX_SLOTS];
static int sFastTexNext;
/* The decoded indices' own pool: the newlib heap is 8 MB for the whole port, and a slot per menu texture would
   eat it (a decode used to fail, and its triangle fall back to the slow path, once the heap ran out). */
static uint8_t sFastTexPool[FASTTEX_POOL_SIZE] __attribute__((aligned(64)));
static uint32_t sFastTexPoolUsed;

/* The slot's index buffer, at least `need` bytes: reused when it is already big enough, and the whole pool
   restarted (every slot dropped) when it runs out. */
static uint8_t *fasttex_buffer(FastTex *ft, uint32_t need) {
    uint32_t bytes = (need + 63u) & ~63u, i;

    if (ft->bufSize >= bytes) {
        return sFastTexPool + ft->bufOff;
    }
    if (bytes > FASTTEX_POOL_SIZE) {
        return NULL;
    }
    if (sFastTexPoolUsed + bytes > FASTTEX_POOL_SIZE) {
        for (i = 0; i < FASTTEX_SLOTS; i++) {
            sFastTex[i].valid = 0;
            sFastTex[i].bufSize = 0;
        }
        sFastTexPoolUsed = 0;
    }
    ft->bufOff = sFastTexPoolUsed;
    ft->bufSize = bytes;
    sFastTexPoolUsed += bytes;
    return sFastTexPool + ft->bufOff;
}

static uint64_t fast_pages_gen(uint32_t first, uint32_t count) {
    uint64_t g = 0xCBF29CE484222325ull;
    uint32_t i;

    for (i = 0; i < count; i++) {
        g = (g ^ gGsPageHash[(first + i) & 511]) * 0x100000001B3ull;
    }
    return g;
}

/* Reads a texture's palette and builds the blend's constants. Kept apart from the index decode: the menus
   upload a different palette to the same two GS pages before each texture, so a cached texture's indices stay
   valid while its palette has to be re-read (256 words) whenever those pages change. */
/* Each row's first and last texel that is not fully transparent, so the span loops can skip the empty margins
   instead of walking them: the menus' wide sheets keep their art in part of the texture, and the rest was over
   a third of every frame's raster. An entry is transparent when its blend constant's top byte is 128 (As = 0).
   The range is conservative for a modulated flat colour (that only lowers alpha further). Rebuilt whenever the
   palette is, since the palette is what decides transparency. */
static void fasttex_rows(FastTex *ft) {
    uint32_t tw = ft->tw, th = ft->th, v;
    const uint8_t *idx = ft->idx;
    const uint32_t *bl = ft->bl;
    uint8_t tr[256];

    for (v = 0; v < 256; v++) {
        tr[v] = (uint8_t)((bl[v] >> 24) != 128); /* 0: the entry draws nothing */
    }
    for (v = 0; v < th; v++) {
        const uint8_t *row = idx + (size_t)v * tw;
        uint32_t lo = 0, hi = tw;

        /* The wide sheets' empty margins are a run of one transparent index, so skip them four texels at a
           time (the rows are aligned: tw is a power of two), then finish a texel at a time. */
        if (tr[row[0]] == 0) {
            uint32_t pat = row[0] * 0x01010101u;

            while (lo + 4 <= tw && *(const uint32_t *)(const void *)(row + lo) == pat) {
                lo += 4;
            }
        }
        while (lo < hi && tr[row[lo]] == 0) {
            lo++;
        }
        if (lo == hi) {
            ft->rowmin[v] = 1;
            ft->rowmax[v] = 0; /* empty */
            continue;
        }
        hi--;
        if (hi > lo && tr[row[hi]] == 0) {
            uint32_t pat = row[hi] * 0x01010101u;

            while (hi >= lo + 4 && *(const uint32_t *)(const void *)(row + hi - 3) == pat) {
                hi -= 4;
            }
        }
        while (hi > lo && tr[row[hi]] == 0) {
            hi--;
        }
        ft->rowmin[v] = (uint16_t)lo;
        ft->rowmax[v] = (uint16_t)hi;
    }
}

static void fasttex_palette(FastTex *ft) {
    uint32_t psm = ft->psm, cbp = ft->cbp, cpsm = ft->cpsm, i, n = psm == 0x13 ? 256u : 16u;

    if (psm == 0x13) {
        for (i = 0; i < 256; i++) {
            uint32_t c = (i & 0xE7) | ((i & 8) << 1) | ((i & 0x10) >> 1);
            ft->pal[i] = Gs_Expand(vram_rw(cbp, 1, cpsm, c & 15, c >> 4, 0, 0), cpsm);
        }
    } else {
        for (i = 0; i < 16; i++) {
            ft->pal[i] = Gs_Expand(vram_rw(cbp, 1, cpsm, i & 7, i >> 3, 0, 0), cpsm);
        }
    }
    sFastTexPals++;
    {
        uint32_t ok = 1, hi = 0, any = 0;

        for (i = 0; i < n; i++) {
            if ((ft->pal[i] >> 24) != 0x80) {
                ok = 0;
            }
            if ((ft->pal[i] >> 24) > 0x80) {
                hi = 1;
            }
            if ((ft->pal[i] >> 24) != 0) {
                any = 1;
            }
        }
        ft->opaque = (int)ok;
        ft->alpha_hi = (int)hi;
        ft->alpha_none = !any;
        for (i = 0; i < n; i++) {
            uint32_t c = ft->pal[i], a = c >> 24;

            if (a > 0x80) {
                /* Alpha above 1.0: the blend saturates, so the pre-multiplied form cannot be used. The entry
                   keeps its colour, and the span blends (Cs - Cd) * As >> 7 + Cd and clamps (MENU_BLEND_BP). */
                ft->bl[i] = (c & 0xFFFFFFu) | ((uint32_t)(128 - (int)a) << 24);
            } else {
                ft->bl[i] = ((c & 0xFF) * a >> 7) | ((((c >> 8) & 0xFF) * a >> 7) << 8) |
                            ((((c >> 16) & 0xFF) * a >> 7) << 16) | ((128 - a) << 24);
            }
        }
    }
    fasttex_rows(ft);
}

typedef struct {
    uint32_t psm, cpsm, tbp, tbw, tw, th, cbp;
    uint64_t clamp, texa;
} FastTexRegs;

/* Decodes the texture registers and applies the conditions the fast paths require. Returns 0 when the state
   can be sampled, else the reject reason (1: format, 2: palette format, 3: size, 4: frame pages, 5: depth
   pages). The mirror decode and the upload-source decode both use this, so they accept exactly the same
   states. */
static int fasttex_regs(int ctx, FastTexRegs *r) {
    uint64_t t0 = gs.tex0[ctx], fr = gs.frame[ctx], zb = gs.zbuf[ctx];
    uint32_t tp0, tp1, fp0, fp1, zp0, zp1;

    r->psm = (uint32_t)(t0 >> 20) & 0x3F;
    r->cpsm = (uint32_t)(t0 >> 51) & 15;
    r->tbp = (uint32_t)(t0 & 0x3FFF);
    r->tbw = (uint32_t)((t0 >> 14) & 0x3F);
    r->tw = 1u << ((t0 >> 26) & 15);
    r->th = 1u << ((t0 >> 30) & 15);
    r->cbp = (uint32_t)((t0 >> 37) & 0x3FFF);
    r->clamp = gs.clamp[ctx];
    r->texa = gs.texa;

    if (r->tbw == 0) {
        r->tbw = 1; /* (the GS treats TBW = 0 as one block wide; the menus' small 32x32 textures use it) */
    }
    if ((r->psm != 0x13 && r->psm != 0x14) || r->cpsm != 0 || r->tw * r->th > 256u * 1024u) {
        return r->psm != 0x13 && r->psm != 0x14 ? 1 : r->cpsm != 0 ? 2 : 3;
    }
    /* A texture that shares pages with the frame or depth buffer being drawn to changes as it is drawn: leave it
       to the slow path (the menus never do this). The depth pages only matter when the depth is read or written:
       a depth-tested-but-masked draw (ZBUF.ZMSK) never touches them. */
    tp0 = r->tbp >> 5;
    /* The last page the texture's bytes occupy, inclusive. (A page of margin used to be hashed too; the
       menus stream different textures through the pages right after each one, so that margin changed every
       frame and no decoded texture was ever reused.) */
    tp1 = (r->tbp + (r->tw * r->th) / (r->psm == 0x13 ? 256u : 512u) - 1u) >> 5;
    /* The colour and depth buffers are the port's fixed 512x448 32-bit ones: 0x70 pages (sys/gfx.h). A
       texture sharing one of those pages changes as it is drawn, so the fast path leaves it to the slow one.
       (This was 120 pages, the largest texture the GS can hold; the eight pages of margin past the depth
       buffer rejected every menu texture placed just above it, which is exactly where the port now puts
       its persistent slots.) */
    fp0 = (uint32_t)(fr & 0x1FF);
    fp1 = fp0 + (GFX_FBW * 64 * GFX_HEIGHT * 4 / 8192) - 1;
    zp0 = (uint32_t)(zb & 0x1FF);
    zp1 = zp0 + (GFX_FBW * 64 * GFX_HEIGHT * 4 / 8192) - 1;
    if (tp1 >= fp0 && tp0 <= fp1) {
        return 4;
    }
    if ((((gs.test[ctx] >> 16) & 1) && ((zb >> 32) & 1) == 0) && tp1 >= zp0 && tp0 <= zp1) {
        return 5;
    }
    return 0;
}

/* N2: rebuild any of the texture's blocks whose mirror write was deferred. */
static int up_materialize_texture(uint32_t tbp, uint32_t tw, uint32_t th, uint32_t psm);

/* The texture the current state draws from, decoded; NULL when the state is not one the fast path can sample
   (only 8-bit paletted textures with a 32-bit palette, as the menus use). */
static FastTex *fasttex_get(int ctx) {
    FastTexRegs r;
    uint64_t idxGen, palGen;
    uint32_t i, u, v, tp0, tp1;
    FastTex *ft;
    int why = fasttex_regs(ctx, &r);
    uint32_t psm, cpsm, tbp, tbw, tw, th, cbp;
    uint64_t cl, ta;

    if (why != 0) {
        sFastTexReject[why - 1]++;
        return NULL;
    }
    psm = r.psm;
    cpsm = r.cpsm;
    tbp = r.tbp;
    tbw = r.tbw;
    tw = r.tw;
    th = r.th;
    cbp = r.cbp;
    cl = r.clamp;
    ta = r.texa;
    tp0 = tbp >> 5;
    tp1 = (tbp + (tw * th) / (psm == 0x13 ? 256u : 512u) - 1u) >> 5;
    /* The pages the decode reads, by address: a texture smaller than one page (the menus' 32x32 face and eye
       sprites are 1 KB) used to give a count of zero here, and a zero-page hash is a constant, so every small
       sprite matched the first one decoded and the characters wore its pixels (flat faces, the dragon's
       details replaced by an egg). */
    idxGen = fast_pages_gen(tp0, tp1 - tp0 + 1);
    /* The palette's own pages, exactly: 256 32-bit entries (4 blocks) for 8-bit, 16 (1 block) for 4-bit. */
    palGen = fast_pages_gen(cbp >> 5, (((cbp + (psm == 0x13 ? 3u : 0u)) >> 5) - (cbp >> 5)) + 1);
    ft = NULL;
    {
        FastTex *addr = NULL, *freeSlot = NULL;

        for (i = 0; i < FASTTEX_SLOTS; i++) {
            FastTex *c = &sFastTex[i];

            /* A decode is a function of the bytes in its pages and of where in them the texture starts: a page's
               hash is its last upload's content, so a slot with this generation and this address holds this
               picture. The generation alone is not enough, since one upload can carry several textures at
               different offsets. (The menus stream dozens of textures through the same pages; matching on the
               address alone decoded them all every frame.) */
            if (c->valid && c->psm == psm && c->tw == tw && c->th == th && c->tbp == tbp && c->tbw == tbw &&
                c->idxGen == idxGen) {
                if (c->palGen != palGen || c->cbp != cbp || c->cpsm != cpsm) {
                    c->cbp = cbp;
                    c->cpsm = cpsm;
                    c->palGen = palGen;
                    fasttex_palette(c);
                }
                c->tbp = tbp;
                c->tbw = tbw;
                c->twlog = (uint32_t)((gs.tex0[ctx] >> 26) & 15);
                c->clamp = cl;
                c->texa = ta;
                sFastTexHits++;
                return c;
            }
            if (c->valid && c->tbp == tbp && c->tbw == tbw && c->psm == psm && c->tw == tw && c->th == th) {
                addr = c; /* this texture's pages changed: its own buffer can be decoded into again */
            }
            if (!c->valid && freeSlot == NULL) {
                freeSlot = c;
            }
        }
        /* Every texture the menus stream shares one address, so reusing the address's slot on every decode threw
           away the picture decoded a moment before and decoded all of them again each frame. Give a new picture
           an unused slot instead; only a full cache recycles the address's own (its buffer already fits). */
        ft = freeSlot != NULL ? freeSlot : addr;
        if (ft == NULL) {
            ft = &sFastTex[sFastTexNext++ % FASTTEX_SLOTS];
            sFastTexFresh++;
        } else if (ft == addr) {
            sFastTexStale++;
        } else {
            sFastTexFresh++;
        }
    }
    ft->idx = fasttex_buffer(ft, tw * th + 4u * th);
    if (ft->idx == NULL) {
        sFastTexReject[2]++;
        return NULL;
    }
    ft->rowmin = (uint16_t *)(void *)(ft->idx + tw * th);
    ft->rowmax = ft->rowmin + th;
    ft->valid = 0;
    ft->tbp = tbp;
    ft->tbw = tbw;
    ft->psm = psm;
    ft->tw = tw;
    ft->th = th;
    ft->cbp = cbp;
    ft->cpsm = cpsm;
    ft->twlog = (uint32_t)((gs.tex0[ctx] >> 26) & 15);
    ft->clamp = cl;
    ft->texa = ta;
    ft->idxGen = idxGen;
    ft->palGen = palGen;
    if (!up_materialize_texture(tbp, tw, th, psm)) {
        ft->valid = 0;
        sFastTexReject[2]++;
        return NULL;
    }
    if (psm == 0x13) {
        if (tw >= 16 && th >= 16) {
            /* A block is 16 x 16 texels = 256 bytes = 64 words: read a word and scatter its four bytes to the
               four texels it holds, rather than recomputing the GS's address arithmetic per texel. */
            int32_t wo[64][4];
            uint32_t v0, u0, w, k;

            for (v0 = 0; v0 < 16; v0++) {
                for (u0 = 0; u0 < 16; u0++) {
                    uint32_t a = sCol8[v0][u0];

                    wo[a >> 2][a & 3] = (int32_t)(v0 * tw + u0);
                }
            }
            for (v0 = 0; v0 < th; v0 += 16) {
                for (u0 = 0; u0 < tw; u0 += 16) {
                    uint32_t base = (tbp + ((v0 >> 1) & ~0x1Fu) * (tbw >> 1) + ((u0 >> 2) & ~0x1Fu) +
                                     kBlock32[(v0 >> 4) & 3][(u0 >> 4) & 7]) << 8;
                    uint32_t wi = (base >> 2) & 0xFFFFF;
                    uint8_t *dst = ft->idx + (size_t)v0 * tw + u0;

                    for (w = 0; w < 64; w++) {
                        uint32_t word = sVram[(wi + w) & 0xFFFFF];
                        const int32_t *d = wo[w];

                        for (k = 0; k < 4; k++) {
                            dst[d[k]] = (uint8_t)(word >> (k * 8));
                        }
                    }
                }
            }
        } else {
            for (v = 0; v < th; v++) {
                for (u = 0; u < tw; u++) {
                    uint32_t a = ((tbp + ((v >> 1) & ~0x1Fu) * (tbw >> 1) + ((u >> 2) & ~0x1Fu) +
                                   kBlock32[(v >> 4) & 3][(u >> 4) & 7]) << 8) + sCol8[v & 15][u & 15];
                    ft->idx[(size_t)v * tw + u] = (uint8_t)(sVram[(a >> 2) & 0xFFFFF] >> ((a & 3) * 8));
                }
            }
        }
        fasttex_palette(ft);
    } else {
        if (tw >= 32 && th >= 16) {
            /* A block is 32 x 16 texels = 256 bytes = 64 words, eight 4-bit texels a word. */
            int32_t wo[64][8];
            uint32_t v0, u0, w, k;

            for (v0 = 0; v0 < 16; v0++) {
                for (u0 = 0; u0 < 32; u0++) {
                    uint32_t a = sCol4[v0][u0];

                    wo[a >> 3][a & 7] = (int32_t)(v0 * tw + u0);
                }
            }
            for (v0 = 0; v0 < th; v0 += 16) {
                for (u0 = 0; u0 < tw; u0 += 32) {
                    uint32_t base = (tbp + ((v0 >> 2) & ~0x1Fu) * (tbw >> 1) + ((u0 >> 2) & ~0x1Fu) +
                                     kBlock16[(v0 >> 4) & 7][(u0 >> 5) & 3]) << 9;
                    uint32_t wi = (base >> 3) & 0xFFFFF;
                    uint8_t *dst = ft->idx + (size_t)v0 * tw + u0;

                    for (w = 0; w < 64; w++) {
                        uint32_t word = sVram[(wi + w) & 0xFFFFF];
                        const int32_t *d = wo[w];

                        for (k = 0; k < 8; k++) {
                            dst[d[k]] = (uint8_t)((word >> (k * 4)) & 0xF);
                        }
                    }
                }
            }
        } else {
            for (v = 0; v < th; v++) {
                for (u = 0; u < tw; u++) {
                    uint32_t a = ((tbp + ((v >> 2) & ~0x1Fu) * (tbw >> 1) + ((u >> 2) & ~0x1Fu) +
                                   kBlock16[(v >> 4) & 7][(u >> 5) & 3]) << 9) + sCol4[v & 15][u & 31];
                    ft->idx[(size_t)v * tw + u] = (uint8_t)((sVram[(a >> 3) & 0xFFFFF] >> ((a & 7) * 4)) & 0xF);
                }
            }
        }
        fasttex_palette(ft);
    }
    ft->valid = 1;
    ft->serial = (uint32_t)++sDecodeSerial;
    sFastTexDecodes++;
    sFastTexTexels += tw * th;
#if defined(PORT_PS3)
    /* One frame's textures, exactly as the sampler sees them (the decoded indices and the colours their palette
       gives), so each can be lined up with the screen and the primitive that drew it. Armed by "bg_arm". */
    if (sTexDumpArmed && (int)sFrame == (int)sTexDumpFrame && sTexDumpLeft > 0) {
        char name[96];
        FILE *f;
        uint32_t k, sum = 0, psum = 0, ncol = psm == 0x13 ? 256u : 16u;

        for (k = 0; k < tw * th; k++) {
            sum = sum * 31u + ft->idx[k];
        }
        for (k = 0; k < ncol; k++) {
            psum = psum * 31u + ft->pal[k];
        }
        UPDUMP_NAME("tx%03d_idx.bin", sTexDumpN);
        f = fopen(name, "wb");
        if (f != NULL) {
            fwrite(ft->idx, 1, (size_t)tw * th, f);
            fclose(f);
        }
        if ((size_t)tw * th * 4u <= sizeof sTexPic) {
            for (k = 0; k < tw * th; k++) {
                uint32_t c = ft->pal[ft->idx[k]];

                sTexPic[k * 4 + 0] = (uint8_t)(c >> 16);
                sTexPic[k * 4 + 1] = (uint8_t)(c >> 8);
                sTexPic[k * 4 + 2] = (uint8_t)c;
                sTexPic[k * 4 + 3] = (uint8_t)(c >> 24);
            }
            UPDUMP_NAME("tx%03d_pic.bin", sTexDumpN);
            f = fopen(name, "wb");
            if (f != NULL) {
                fwrite(sTexPic, 4, (size_t)tw * th, f);
                fclose(f);
            }
        }
        UPDUMP_NAME("tx%03d_pal.bin", sTexDumpN);
        f = fopen(name, "wb");
        if (f != NULL) {
            uint8_t q[4];

            for (k = 0; k < ncol; k++) {
                uint32_t c = ft->pal[k];

                q[0] = (uint8_t)c; q[1] = (uint8_t)(c >> 8); q[2] = (uint8_t)(c >> 16); q[3] = (uint8_t)(c >> 24);
                fwrite(q, 1, 4, f);
            }
            fclose(f);
        }
        fprintf(stderr, "bt3: TEXDUMP %d frame=%u serial=%u tbp=%04x tbw=%u psm=%02x tw=%u th=%u cbp=%04x cpsm=%02x idxsum=%08x palsum=%08x\n",
                sTexDumpN, (unsigned)sFrame, ft->serial, tbp, tbw, psm, tw, th, cbp, cpsm, sum, psum);
        fflush(stderr);
        sTexDumpN++;
        sTexDumpLeft--;
    }
#endif
    return ft;
}

/* ---- N1: the uploads' own source data.
   transfer_data writes the GS mirror from the game's linear source. For a full-block upload the backend can
   decode the texture straight from that source instead of from the swizzled mirror, which is the first step
   towards not writing the mirror for uploads only the backend samples. The menus upload a paletted texture
   as a 32-bit picture (the same bytes, four to a word), so a record can also describe a texture whose
   sampling format differs from the upload's; menu2d_map() composes the two layouts.
   The record remembers the last upload at each destination key; the block writers say whether a later upload
   has covered any of the blocks a texture spans, in which case the record no longer describes them. */
typedef struct {
    int valid;
    uint32_t dbp, dbw, dpsm, tw, th, bytes;
    const uint8_t *src;
    uint64_t hash;   /* the content of the bytes last recorded at this key (0: not hashed) */
    uint32_t serial; /* one per recorded upload: a stable identity for the expanded texture */
    uint32_t frame;  /* the frame the source pointer was refreshed in (N2 materialisation trusts only this one) */
} UpSource;
#define UP_SOURCE_SLOTS 512
static UpSource sUpSource[UP_SOURCE_SLOTS];
static uint32_t sUpSerial; /* one per recorded upload (0 means "not a recorded upload") */
/* The recorded upload that last wrote each 256-byte GS block. A palette upload sits next to its pixels
   in the same 8 KB page, so a page-granular writer would invalidate the pixel record as soon as the
   palette followed it; at block granularity the two do not overlap. A rect's blocks are not always
   contiguous, so a record marks the whole range it could cover: a later upload to any of those blocks
   invalidates it, which is conservative (a fallback to the mirror decode) but never stale. */
static uint32_t sUpBlockWriter[0x4000];
/* N2: the mirror does not hold this block's bytes; the record named by sUpBlockWriter does. Set when the
   native path owns a streamed upload and its mirror write is skipped, cleared when anything writes the
   block eagerly or materialises it. */
static uint8_t sUpSkipped[0x4000];
static unsigned sUpSkipCalls, sUpMaterialized, sUpMatFail;
static unsigned long long sUpSkipBytes;
static unsigned sUpDbg3000; /* temporary N1 diagnosis */

static int sMenu2dSource = -1;
static int sMenu2dSkipMirror = -1;
static unsigned sMenu2dHits, sMenu2dMisses, sMenu2dNoRec, sMenu2dStale;
static unsigned sMenu2dMapNew, sMenu2dMapHit; /* temporary N1 diagnosis */

/* Reads test_menu2d once: N1's direct-source decode. */
static int menu2d_source_on(void) {
    if (sMenu2dSource < 0) {
        extern int Port_Setting(const char *name, int def);

        sMenu2dSource = Port_Setting("test_menu2d", 0) != 0;
    }
    return sMenu2dSource;
}

/* Reads test_menu2d_skipmirror once: N2's deferred mirror writes. Off by default; the hardware build
   turns it on only for measurement. */
static int menu2d_skipmirror_on(void) {
    if (sMenu2dSkipMirror < 0) {
        extern int Port_Setting(const char *name, int def);

        sMenu2dSkipMirror = Port_Setting("test_menu2d_skipmirror", 0) != 0;
    }
    return sMenu2dSkipMirror;
}

/* The uploads the direct decode can describe: a full-pitch, whole-page rectangle of 32-bit, 8-bit or
   4-bit data starting at the rectangle's origin. The caller marks the blocks as one contiguous run. */
static int up_source_eligible(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t tx, uint32_t ty,
                              uint32_t tw, uint32_t th, uint32_t tpos0, uint32_t bytes) {
    uint32_t need;

    (void)dbp;
    if ((dpsm != 0x13 && dpsm != 0x14 && dpsm != 0x00) || tx != 0 || ty != 0 || tpos0 != 0) {
        return 0;
    }
    if (tw == 0 || th == 0 || (tw & (tw - 1)) != 0 || (th & (th - 1)) != 0) {
        return 0;
    }
    need = dpsm == 0x00 ? tw * th * 4u : dpsm == 0x13 ? tw * th : tw * th / 2;
    if (bytes != need) {
        return 0;
    }
    if (dbw == 0) {
        dbw = 1;
    }
    if (tw != dbw * 64u) {
        return 0;
    }
    if (th < (dpsm == 0x14 ? 128u : dpsm == 0x13 ? 64u : 32u)) {
        return 0;
    }
    return 1;
}

/* N2: whether this upload's mirror write can wait. Every 32-bit picture the native path can decode
   from its source is deferred: the menus stream these to the same addresses every frame (so the upload
   key was seen before), the previous frame was a fully claimed menu frame, and menu2d_source() reads
   the source, not the mirror. The movie's display-buffer pictures and the first send of a key keep
   their eager write, as does everything the direct decode cannot describe. */
static int up_source_skip_mirror(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t tx, uint32_t ty,
                                 uint32_t tw, uint32_t th, uint32_t tpos0, uint32_t bytes, int fbpic) {
    if (!menu2d_skipmirror_on() || !menu2d_source_on() || gGs2d == NULL || !gGs2dFrameClaimed) {
        return 0;
    }
    if (dpsm != 0x00 || fbpic) {
        return 0;
    }
    return up_source_eligible(dbp, dbw, dpsm, tx, ty, tw, th, tpos0, bytes);
}

/* Records a full-block upload's source, or returns NULL when this upload is not one the direct decode can
   describe (a sub-rectangle, an unsupported format, a size that does not match the rectangle). The caller
   then marks the blocks as written by no record, which invalidates any older record overlapping them. */
static UpSource *up_source_put(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t tx, uint32_t ty,
                               uint32_t tw, uint32_t th, uint32_t tpos0, uint32_t bytes,
                               const uint8_t *src, uint64_t hash) {
    UpSource *rec = NULL;
    uint32_t i;

    if (!up_source_eligible(dbp, dbw, dpsm, tx, ty, tw, th, tpos0, bytes)) {
        return NULL;
    }
    if (dbw == 0) {
        dbw = 1;
    }
    for (i = 0; i < UP_SOURCE_SLOTS; i++) {
        if (sUpSource[i].valid && sUpSource[i].dbp == dbp && sUpSource[i].dbw == dbw &&
            sUpSource[i].dpsm == dpsm && sUpSource[i].tw == tw && sUpSource[i].th == th &&
            sUpSource[i].bytes == bytes) {
            rec = &sUpSource[i];
            break;
        }
    }
    if (rec == NULL) {
        for (i = 0; i < UP_SOURCE_SLOTS; i++) {
            if (!sUpSource[i].valid) {
                rec = &sUpSource[i];
                break;
            }
        }
    }
    if (rec == NULL) {
        /* Recycle the oldest serial. Its block writers still name that serial, and serials are never reused,
           so the lookup by serial finds no record and the draw falls back to the mirror decode: recycling
           can lose the direct path for a texture, never correctness. */
        rec = &sUpSource[0];
        for (i = 1; i < UP_SOURCE_SLOTS; i++) {
            if (sUpSource[i].serial < rec->serial) {
                rec = &sUpSource[i];
            }
        }
    }
    rec->valid = 1;
    rec->dbp = dbp;
    rec->dbw = dbw;
    rec->dpsm = dpsm;
    rec->tw = tw;
    rec->th = th;
    rec->bytes = bytes;
    rec->src = src;
    rec->hash = hash;
    rec->serial = ++sUpSerial;
    rec->frame = (uint32_t)sFrame;
    return rec;
}

/* The same upload was skipped because its bytes are already in the mirror: the record's contents stay
   valid, but point it at the source just offered so it cannot outlive the game buffer it named. The serial
   stays the same, so the backend's texture cache keeps the expansion across frames. When the record was
   recycled, this makes a new one: the source still holds the bytes the mirror has. */
static UpSource *up_source_touch(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t tx, uint32_t ty,
                                 uint32_t tw, uint32_t th, uint32_t tpos0, uint32_t bytes,
                                 const uint8_t *src, uint64_t hash) {
    uint32_t i;

    if (tpos0 != 0) {
        return NULL;
    }
    if (dbw == 0) {
        dbw = 1;
    }
    for (i = 0; i < UP_SOURCE_SLOTS; i++) {
        UpSource *rec = &sUpSource[i];

        if (rec->valid && rec->dbp == dbp && rec->dbw == dbw && rec->dpsm == dpsm &&
            rec->tw == tw && rec->th == th && rec->bytes == bytes) {
            rec->src = src;
            rec->hash = hash;
            rec->frame = (uint32_t)sFrame;
            return rec;
        }
    }
    return up_source_put(dbp, dbw, dpsm, tx, ty, tw, th, tpos0, bytes, src, hash);
}

/* The palette a texture draws with, decoded from the mirror. Palettes stay eagerly written (one or two
   blocks), and their pages are read by every texture decode, so this is a small cache like the fast path's
   palette half. Keyed by the palette pages' generation, which changes only when they are re-uploaded. */
typedef struct {
    int valid;
    uint32_t cbp, cpsm, psm;
    uint64_t pal_gen;
    uint32_t pal[256];
    int opaque, alpha_hi, alpha_none;
} PalSlot;
#define PAL_SLOTS 16
static PalSlot sPalSlots[PAL_SLOTS];
static int sPalNext;

static PalSlot *palette_slot(uint32_t cbp, uint32_t cpsm, uint32_t psm, uint64_t pal_gen) {
    uint32_t i, n = psm == 0x13 ? 256u : 16u;
    PalSlot *p;

    for (i = 0; i < PAL_SLOTS; i++) {
        p = &sPalSlots[i];
        if (p->valid && p->cbp == cbp && p->cpsm == cpsm && p->psm == psm && p->pal_gen == pal_gen) {
            return p;
        }
    }
    p = &sPalSlots[sPalNext++ % PAL_SLOTS];
    p->valid = 0;
    if (psm == 0x13) {
        for (i = 0; i < 256; i++) {
            uint32_t c = (i & 0xE7) | ((i & 8) << 1) | ((i & 0x10) >> 1);

            p->pal[i] = Gs_Expand(vram_rw(cbp, 1, cpsm, c & 15, c >> 4, 0, 0), cpsm);
        }
    } else {
        for (i = 0; i < 16; i++) {
            p->pal[i] = Gs_Expand(vram_rw(cbp, 1, cpsm, i & 7, i >> 3, 0, 0), cpsm);
        }
    }
    {
        uint32_t ok = 1, hi = 0, any = 0;

        for (i = 0; i < n; i++) {
            if ((p->pal[i] >> 24) != 0x80) {
                ok = 0;
            }
            if ((p->pal[i] >> 24) > 0x80) {
                hi = 1;
            }
            if ((p->pal[i] >> 24) != 0) {
                any = 1;
            }
        }
        p->opaque = (int)ok;
        p->alpha_hi = (int)hi;
        p->alpha_none = !any;
    }
    p->valid = 1;
    p->cbp = cbp;
    p->cpsm = cpsm;
    p->psm = psm;
    p->pal_gen = pal_gen;
    return p;
}

/* The recorded upload that last wrote a block, by the serial the block writer kept. */
static UpSource *up_source_by_serial(uint32_t serial) {
    uint32_t i;

    for (i = 0; i < UP_SOURCE_SLOTS; i++) {
        if (sUpSource[i].valid && sUpSource[i].serial == serial) {
            return &sUpSource[i];
        }
    }
    return NULL;
}

/* N2: put a deferred 32-bit record's bytes back into the mirror. Only the blocks the record still owns
   are written, so a later upload that reuses part of the rectangle is not clobbered with older data.
   The caller has checked that the record's source was refreshed this frame: the game reuses the buffer
   that carried the upload as soon as its packet is consumed. */
static void up_replay32(const UpSource *rec) {
    uint32_t bw = rec->dbw ? rec->dbw : 1;
    uint32_t v, u, b;

    for (v = 0; v < rec->th; v++) {
        const uint8_t *row = rec->src + (size_t)v * rec->tw * 4u;
        const uint16_t *in = sIn32[v & 31];
        uint32_t base = (rec->dbp + (v >> 5) * 32u * bw) << 6;

        for (u = 0; u < rec->tw; u++) {
            uint32_t word = (base + ((u >> 6) << 11) + in[u & 63]) & 0xFFFFFu;
            uint32_t blk = word >> 6;
            uint32_t val;

            if (sUpBlockWriter[blk] != rec->serial || !sUpSkipped[blk]) {
                continue;
            }
            memcpy(&val, row + (size_t)u * 4u, 4);
#if defined(PORT_PS3)
            val = __builtin_bswap32(val);
#endif
            sVram[word] = val;
        }
    }
    for (b = 0; b < rec->bytes / 256u; b++) {
        uint32_t blk = (rec->dbp + b) & 0x3FFF;

        if (sUpBlockWriter[blk] == rec->serial) {
            sUpSkipped[blk] = 0;
        }
    }
}

static int up_materialize_block(uint32_t blk) {
    uint32_t serial = sUpBlockWriter[blk];
    UpSource *rec = serial != 0 ? up_source_by_serial(serial) : NULL;

    if (rec == NULL || rec->dpsm != 0x00 || rec->frame != (uint32_t)sFrame) {
        sUpMatFail++;
        return 0;
    }
    up_replay32(rec);
    if (sUpSkipped[blk] != 0) {
        sUpMatFail++;
        return 0;
    }
    sUpMaterialized++;
    return 1;
}

/* The software decoder calls this before reading a texture: any block whose eager write was deferred is
   rebuilt from the record that still owns it. Everything the menus defer is a full-pitch 32-bit picture
   whose blocks are contiguous, so a conservative range from tbp is enough. */
static int up_materialize_texture(uint32_t tbp, uint32_t tw, uint32_t th, uint32_t psm) {
    uint32_t texels = tw * th;
    uint32_t texbytes = psm == 0x13 ? texels : (texels + 1u) / 2u;
    uint32_t blocks = (texbytes + 255u) >> 8, i;

    for (i = 0; i < blocks; i++) {
        uint32_t blk = (tbp + i) & 0x3FFF;

        if (sUpSkipped[blk] && !up_materialize_block(blk)) {
            return 0;
        }
    }
    return 1;
}

/* ---- N1 cross-format: a paletted texture uploaded as a 32-bit picture.
   The menus store an 8- or 4-bit texture in a 32-bit image (the same bytes, four to a word). The GS writes
   it with the 32-bit layout and samples it with the 8-/4-bit one, so each texel reads a fixed byte of the
   upload's linear source. The map is that permutation for one upload/sample shape: `source byte << 1`, bit 0
   set when the texel takes the high nibble (4-bit sources). */
typedef struct {
    int valid;
    uint32_t uw, uh, dbw, w, h, tbw, psm;
    uint32_t id;    /* unique per built map; the backend caches by this, not by the address */
    uint32_t bytes; /* the map's allocation size; the cache keeps its memory bounded */
    uint32_t used;  /* the use stamp, for evicting the least recently used map */
    uint32_t *map;
} Menu2dMap;
#define MENU2D_MAP_SLOTS 32
#define MENU2D_MAP_BYTES (3u * 1024u * 1024u) /* the C heap is 8 MB, shared with the rest of the port */
static Menu2dMap sMenu2dMap[MENU2D_MAP_SLOTS];
static uint32_t sMenu2dMapClock;
static uint32_t sMenu2dMapSerial;
static size_t sMenu2dMapBytes;

static const uint32_t *menu2d_map(const UpSource *rec, uint32_t psm, uint32_t w, uint32_t h, uint32_t tbw,
                                  uint32_t *id_out) {
    Menu2dMap *slot;
    uint32_t *perm, *map;
    uint32_t i, u, v, x, y, need, bytes = rec->bytes;

    *id_out = 0;
    for (i = 0; i < MENU2D_MAP_SLOTS; i++) {
        slot = &sMenu2dMap[i];
        if (slot->valid && slot->uw == rec->tw && slot->uh == rec->th && slot->dbw == rec->dbw &&
            slot->w == w && slot->h == h && slot->tbw == tbw && slot->psm == psm) {
            sMenu2dMapHit++;
            slot->used = ++sMenu2dMapClock;
            *id_out = slot->id;
            return slot->map;
        }
    }
    need = (uint32_t)((size_t)w * h * sizeof(*map));
    if (bytes > 0x400000u || (uint64_t)w * h > 0x100000u || need > MENU2D_MAP_BYTES) {
        return NULL;
    }
    /* Take a free slot, else the least recently used one. The records and the backend's texture
       slots identify a map by its id, not its address, so a map may be freed at any time. */
    slot = NULL;
    for (i = 0; i < MENU2D_MAP_SLOTS; i++) {
        if (!sMenu2dMap[i].valid) {
            slot = &sMenu2dMap[i];
            break;
        }
    }
    if (slot == NULL) {
        slot = &sMenu2dMap[0];
        for (i = 1; i < MENU2D_MAP_SLOTS; i++) {
            if (sMenu2dMap[i].used < slot->used) {
                slot = &sMenu2dMap[i];
            }
        }
    }
    if (slot->valid) {
        free(slot->map);
        sMenu2dMapBytes -= slot->bytes;
        slot->valid = 0;
    }
    while (sMenu2dMapBytes + need > MENU2D_MAP_BYTES) {
        Menu2dMap *victim = NULL;

        for (i = 0; i < MENU2D_MAP_SLOTS; i++) {
            if (sMenu2dMap[i].valid && (victim == NULL || sMenu2dMap[i].used < victim->used)) {
                victim = &sMenu2dMap[i];
            }
        }
        if (victim == NULL) {
            break;
        }
        free(victim->map);
        sMenu2dMapBytes -= victim->bytes;
        victim->valid = 0;
    }
    perm = malloc((size_t)bytes * sizeof(*perm));
    map = malloc((size_t)w * h * sizeof(*map));
    if (perm == NULL || map == NULL) {
        free(perm);
        free(map);
        return NULL;
    }
    for (i = 0; i < bytes; i++) {
        perm[i] = 0xFFFFFFFFu;
    }
    /* The 32-bit write layout: every source byte's place in the upload's destination. */
    for (v = 0; v < rec->th; v++) {
        for (u = 0; u < rec->tw; u++) {
            uint32_t word = (((v & ~31u) * rec->dbw + ((u >> 1) & ~31u) +
                              kBlock32[(v >> 3) & 3][(u >> 3) & 7]) << 6) + kCol32[v & 7][u & 7];
            uint32_t at = (v * rec->tw + u) * 4;

            if ((uint64_t)word * 4 + 3 >= bytes) {
                goto fail; /* the rectangle does not fit the recorded byte count */
            }
            perm[word * 4 + 0] = at + 0;
            perm[word * 4 + 1] = at + 1;
            perm[word * 4 + 2] = at + 2;
            perm[word * 4 + 3] = at + 3;
        }
    }
    /* The paletted read layout: which destination byte each texel samples. */
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            uint32_t s, high = 0;

            if (psm == 0x13) {
                s = ((((y >> 1) & ~31u) * (tbw >> 1) + ((x >> 2) & ~31u) +
                      kBlock32[(y >> 4) & 3][(x >> 4) & 7]) << 8) + sCol8[y & 15][x & 15];
            } else {
                uint32_t nib = ((((y >> 2) & ~31u) * (tbw >> 1) + ((x >> 2) & ~31u) +
                                 kBlock16[(y >> 4) & 7][(x >> 5) & 3]) << 9) + sCol4[y & 15][x & 31];

                s = nib >> 1;
                high = nib & 1;
            }
            if (s >= bytes || perm[s] == 0xFFFFFFFFu) {
                goto fail; /* the sample reaches a byte the upload did not write */
            }
            map[(size_t)y * w + x] = (perm[s] << 1) | high;
        }
    }
    free(perm);
    slot->valid = 1;
    slot->uw = rec->tw;
    slot->uh = rec->th;
    slot->dbw = rec->dbw;
    slot->w = w;
    slot->h = h;
    slot->tbw = tbw;
    slot->psm = psm;
    slot->id = ++sMenu2dMapSerial;
    slot->used = ++sMenu2dMapClock;
    slot->bytes = (uint32_t)((size_t)w * h * sizeof(*map));
    slot->map = map;
    sMenu2dMapBytes += slot->bytes;
    sMenu2dMapNew++;
    *id_out = slot->id;
    return map;
fail:
    free(perm);
    free(map);
    return NULL;
}

/* The current state's texture decoded from its upload's source. 0 means the state or the record is not one
   this path describes, and the caller falls back to the mirror decode. */
static int menu2d_source(int ctx, Gs2dTexture *out) {
    FastTexRegs r;
    UpSource *rec;
    PalSlot *pal;
    uint32_t i, texels, texbytes, blocks, serial;
    uint64_t palGen;

    out->map = NULL;
    out->map_id = 0;
    if (!menu2d_source_on() || fasttex_regs(ctx, &r) != 0) {
        return 0;
    }
    /* The block writer names the upload that last wrote the texture's first block; every block the texture
       spans must still carry that serial (a later upload to part of it makes the record stale). */
    serial = sUpBlockWriter[r.tbp & 0x3FFF];
    rec = serial != 0 ? up_source_by_serial(serial) : NULL;
    texels = r.tw * r.th;
    texbytes = r.psm == 0x13 ? texels : (texels + 1u) / 2u;
    blocks = (texbytes + 255u) >> 8;
    if (rec == NULL || rec->dbp != r.tbp || rec->bytes < texbytes) {
        sMenu2dNoRec++;
        if (perf_log_on() && sFrame == 850 && sMenu2dNoRec <= 8) {
            unsigned k, shown = 0;

            fprintf(stderr, "bt3: M2D norec tbp=%04x tbw=%u psm=%02x tw=%u th=%u cbp=%04x tex0=%016llx mirror=",
                    r.tbp, r.tbw, r.psm, r.tw, r.th, r.cbp, (unsigned long long)gs.tex0[ctx]);
            for (k = 0; k < 16; k++) {
                fprintf(stderr, "%02x", vram_rw(r.tbp, r.tbw, r.psm, k, 0, 0, 0) & 0xFF);
            }
            fprintf(stderr, " nextrow=");
            for (k = 0; k < 16; k++) {
                fprintf(stderr, "%02x", vram_rw(r.tbp, r.tbw, r.psm, k, 1, 0, 0) & 0xFF);
            }
            fprintf(stderr, "\n");
            for (k = 0; k < UP_SOURCE_SLOTS && shown < 4; k++) {
                UpSource *c = &sUpSource[k];

                if (c->valid && c->dbp == r.tbp) {
                    fprintf(stderr, "bt3:   rec dbp=%04x dbw=%u psm=%02x tw=%u th=%u bytes=%u serial=%u\n",
                            c->dbp, c->dbw, c->dpsm, c->tw, c->th, c->bytes, c->serial);
                    shown++;
                }
            }
            fflush(stderr);
        }
        return 0;
    }
    for (i = 0; i < blocks; i++) {
        if (sUpBlockWriter[(r.tbp + i) & 0x3FFF] != serial) {
            sMenu2dStale++;
            if (perf_log_on() && sFrame == 850 && sMenu2dStale <= 8) {
                fprintf(stderr, "bt3: M2D stale tbp=%04x tbw=%u psm=%02x tw=%u th=%u cbp=%04x "
                                "rec(dbp=%04x dbw=%u serial=%u) block=%04x writer=%u\n",
                        r.tbp, r.tbw, r.psm, r.tw, r.th, r.cbp,
                        rec->dbp, rec->dbw, rec->serial, (r.tbp + i) & 0x3FFF,
                        sUpBlockWriter[(r.tbp + i) & 0x3FFF]);
                fflush(stderr);
            }
            return 0;
        }
    }
    if (rec->dpsm == r.psm) {
        /* The source is exactly the texture, linear and row-major. */
        if (rec->tw != r.tw || rec->th != r.th) {
            sMenu2dNoRec++;
            return 0;
        }
        out->src_psm = rec->dpsm;
    } else if (rec->dpsm == 0x00 && (r.psm == 0x13 || r.psm == 0x14)) {
        out->map = menu2d_map(rec, r.psm, r.tw, r.th, r.tbw, &out->map_id);
        if (out->map == NULL) {
            sMenu2dNoRec++;
            return 0;
        }
        out->src_psm = 0x00;
    } else {
        sMenu2dNoRec++;
        return 0;
    }
    palGen = fast_pages_gen(r.cbp >> 5, (((r.cbp + (r.psm == 0x13 ? 3u : 0u)) >> 5) - (r.cbp >> 5)) + 1);
    pal = palette_slot(r.cbp, r.cpsm, r.psm, palGen);
    out->idx = NULL;
    out->pal = pal->pal;
    out->src = rec->src;
    out->src_w = rec->tw;
    out->src_h = rec->th;
    out->width = r.tw;
    out->height = r.th;
    out->twlog = (uint32_t)((gs.tex0[ctx] >> 26) & 15);
    out->psm = r.psm;
    out->tbw = r.tbw;
    out->serial = rec->serial;
    out->content = rec->hash;
    out->pal_gen = palGen;
    out->texa = r.texa;
    out->opaque = pal->opaque;
    out->alpha_hi = pal->alpha_hi;
    out->alpha_none = pal->alpha_none;
    return 1;
}

/* The accelerated backend's view of the cache above. Same decode, same palette; the backend only
   reads it and uploads its own copy, so the cache stays the reference's. */
int Gs_2dTexture(int ctx, Gs2dTexture *out) {
    FastTex *ft;

    out->src = NULL;
    out->map = NULL;
    out->map_id = 0;
    out->content = 0;
    if (menu2d_source_on()) {
        if (menu2d_source(ctx, out)) {
            sMenu2dHits++;
            return 1;
        }
        sMenu2dMisses++;
    }
    ft = fasttex_get(ctx);

    if (ft == NULL) {
        return 0;
    }
    out->idx = ft->idx;
    out->pal = ft->pal;
    out->width = ft->tw;
    out->height = ft->th;
    out->twlog = ft->twlog;
    out->psm = ft->psm;
    out->tbw = ft->tbw;
    out->serial = ft->serial;
    out->pal_gen = ft->palGen;
    out->texa = ft->texa;
    out->opaque = ft->opaque;
    out->alpha_hi = ft->alpha_hi;
    out->alpha_none = ft->alpha_none;
    return 1;
}

/* ------------------------------------------------------------------------------------------------ pixels */

static void pixel(Target *sf, int ctx, int x, int y, uint32_t z, uint32_t src) {
    static unsigned pxc = 0;
#if defined(PORT_PS3)
    if (pxc < 5) { pxc++; fprintf(stderr, "bt3: pixel x=%d y=%d prim=%u xyoff=%llu\n", x, y, (unsigned)(gs.prim & 7), (unsigned long long)gs.xyoffset[ctx]); fflush(stderr); }
#endif
    uint64_t test = gs.test[ctx], al = gs.alpha[ctx], zb = gs.zbuf[ctx], pr = gs.prim;
    uint64_t sc = gs.scissor[ctx], fr = gs.frame[ctx];
    uint32_t fbp = (fr & 0x1FF) << 5, fbw = (fr >> 16) & 0x3F, fpsm = (fr >> 24) & 0x3F;
    uint32_t d, sr, sg, sb, sa, out[3], zbp, zpsm, zmax;
    int i, write_rgb = 1, write_z = !((zb >> 32) & 1);

    /* BT3_GS_PROBE=x,y: in the BT3_GS_DUMP frame, report every primitive that reaches this pixel */
    if (sDumpFrame == (int)sFrame && x == sProbeX && y == sProbeY) {
        uint64_t t0 = gs.tex0[ctx];
        fprintf(stderr, "  probe: prim %llx z %08x src %08x | tex %04x psm %02x %ux%u tcc %u tfx %u cbp %04x | alpha %llx test %llx frame %llx zbuf %llx clamp %llx | depth there %08x\n",
                (unsigned long long)gs.prim, z, src, (unsigned)(t0 & 0x3FFF), (unsigned)((t0 >> 20) & 0x3F), 1u << ((t0 >> 26) & 15),
                1u << ((t0 >> 30) & 15), (unsigned)((t0 >> 34) & 1), (unsigned)((t0 >> 35) & 3), (unsigned)((t0 >> 37) & 0x3FFF),
                (unsigned long long)gs.alpha[ctx], (unsigned long long)gs.test[ctx], (unsigned long long)gs.frame[ctx],
                (unsigned long long)gs.zbuf[ctx], (unsigned long long)gs.clamp[ctx],
                vram_rw((uint32_t)(gs.zbuf[ctx] & 0x1FF) << 5, (uint32_t)((gs.frame[ctx] >> 16) & 0x3F), 0x30 | (uint32_t)((gs.zbuf[ctx] >> 24) & 15), (uint32_t)x, (uint32_t)y, 0, 0));
    }

    if (x < (int)(sc & 0x7FF) || x > (int)((sc >> 16) & 0x7FF) || y < (int)((sc >> 32) & 0x7FF) || y > (int)((sc >> 48) & 0x7FF) ||
        x < 0 || y < 0 || x >= SURF_W || y >= SURF_H) {
        sPix[0]++;
        return;
    }
    sa = src >> 24;
#if defined(PORT_PS3)
    /* Temporary profiling: pixel-weighted use of the GS features menus rely on. */
    if ((pr >> 4) & 1) {
        uint32_t tpsm = (uint32_t)(gs.tex0[ctx] >> 20) & 0x3F;
        if (tpsm == 0x13 || tpsm == 0x1B) sProfTex[1]++;
        else if (tpsm == 0x14 || tpsm == 0x24 || tpsm == 0x2C) sProfTex[0]++;
        else if (tpsm == 0x02 || tpsm == 0x0A) sProfTex[2]++;
        else sProfTex[3]++;
    }
    if ((pr >> 6) & 1) sProfBlend++;
    if ((test >> 16) & 1) sProfDepth++;
    if (test & 1) sProfAlpha++;
#endif
    if (test & 1) { /* alpha test */
        uint32_t ref = (test >> 4) & 0xFF;
        int pass;
        switch ((test >> 1) & 7) {
        case 0: pass = 0; break;
        case 1: pass = 1; break;
        case 2: pass = sa < ref; break;
        case 3: pass = sa <= ref; break;
        case 4: pass = sa == ref; break;
        case 5: pass = sa >= ref; break;
        case 6: pass = sa > ref; break;
        default: pass = sa != ref; break;
        }
        if (!pass) {
            switch ((test >> 12) & 3) {
            case 0: sPix[1]++; return;             /* keep */
            case 1: write_z = 0; break;            /* frame buffer only */
            case 2: write_rgb = 0; break;          /* z only */
            default: write_z = 0; break;           /* RGB only */
            }
        }
    }
    /* The depth buffer lives in GS memory like everything else (the game clears it by drawing into it as a frame
       buffer and reads it as a texture): ZBUF.ZBP, the frame's width, format 0x30 + ZBUF.PSM. */
    zbp = (uint32_t)(zb & 0x1FF) << 5;
    zpsm = 0x30 | (uint32_t)((zb >> 24) & 15);
    zmax = Gs_PsmBits(zpsm) == 32 ? 0xFFFFFFFFu : Gs_PsmBits(zpsm) == 24 ? 0xFFFFFFu : 0xFFFFu;
    if (z > zmax) {
        z = zmax;
    }
    if ((test >> 16) & 1) { /* depth test */
#if defined(PORT_PS3)
        sProfDepthFunc[(test >> 17) & 3]++;
#endif
        uint32_t zd = vram_rw(zbp, fbw, zpsm, (uint32_t)x, (uint32_t)y, 0, 0);
        switch ((test >> 17) & 3) {
        case 0: sPix[2]++; return;
        case 1: break;
        case 2: if (z < zd) { sPix[2]++; return; } break;
        default: if (z <= zd) { sPix[2]++; return; } break;
        }
    }
#if defined(PORT_PS3)
    if (!write_z) sProfDepthWrite++;
#endif
    d = vram_rw(fbp, fbw, fpsm, (uint32_t)x, (uint32_t)y, 0, 0);
    if (Gs_PsmBits(fpsm) == 16) {
        d = (d & 31) << 3 | ((d >> 5) & 31) << 11 | ((d >> 10) & 31) << 19 | ((d & 0x8000) ? 0x80000000u : 0);
    } else if (fpsm == 1) {
        d |= 0x80000000u;
    }
    sr = src & 0xFF; sg = (src >> 8) & 0xFF; sb = (src >> 16) & 0xFF;
    out[0] = sr; out[1] = sg; out[2] = sb;
    if ((pr >> 6) & 1) { /* blending: ((A - B) * C >> 7) + D */
        uint32_t s[3] = {sr, sg, sb};
        uint32_t c = ((al >> 4) & 3) == 0 ? sa : ((al >> 4) & 3) == 1 ? d >> 24 : (uint32_t)((al >> 32) & 0xFF);
        for (i = 0; i < 3; i++) {
            int dc = (int)((d >> (8 * i)) & 0xFF);
            int a = (al & 3) == 0 ? (int)s[i] : (al & 3) == 1 ? dc : 0;
            int b = ((al >> 2) & 3) == 0 ? (int)s[i] : ((al >> 2) & 3) == 1 ? dc : 0;
            int dd = ((al >> 6) & 3) == 0 ? (int)s[i] : ((al >> 6) & 3) == 1 ? dc : 0;
            int v = (((a - b) * (int)c) >> 7) + dd;
            out[i] = v < 0 ? 0 : v > 255 ? 255 : (uint32_t)v;
        }
    }
    if (write_rgb) {
        /* FRAME.FBMSK: bits that are set are NOT written. The game depends on it (it moves single channels
           between the depth buffer, the frame's alpha byte and work buffers, sometimes through a 16-bit view
           of 32-bit memory). The mask is given for 32-bit pixels and narrows with the format. */
        uint32_t c = out[0] | out[1] << 8 | out[2] << 16 | sa << 24, m = (uint32_t)(fr >> 32), old;
        if (Gs_PsmBits(fpsm) == 16) {
            c = out[0] >> 3 | (out[1] >> 3) << 5 | (out[2] >> 3) << 10 | (sa & 0x80) << 8;
            m = ((m >> 3) & 0x1F) | ((m >> 6) & 0x3E0) | ((m >> 9) & 0x7C00) | ((m >> 16) & 0x8000);
        }
        if (m != 0) {
#if defined(PORT_PS3)
            sProfMask++;
#endif
            old = vram_rw(fbp, fbw, fpsm, (uint32_t)x, (uint32_t)y, 0, 0);
            c = (old & m) | (c & ~m);
        }
        vram_rw(fbp, fbw, fpsm, (uint32_t)x, (uint32_t)y, 1, c);
        sf->drawn++;
        sPix[3]++;
    }
    if (write_z) {
        vram_rw(zbp, fbw, zpsm, (uint32_t)x, (uint32_t)y, 1, z);
    }
}

/* Vertex colour and texture combined (TEX0.TFX / TCC). */
static uint32_t shade(int ctx, uint32_t vc, float s, float t, float q, int u, int v) {
    uint64_t pr = gs.prim, t0 = gs.tex0[ctx];
    uint32_t tc, c[4], out = 0, tfx = (t0 >> 35) & 3, tcc = (t0 >> 34) & 1;
    int i;

    if (!((pr >> 4) & 1)) {
        return vc;
    }
    if ((pr >> 8) & 1) {
        tc = texel(ctx, u >> 4, v >> 4);
    } else {
        float w = q != 0.0f ? 1.0f / q : 1.0f;
        tc = texel(ctx, (int)(s * w * (float)(1u << ((t0 >> 26) & 15))), (int)(t * w * (float)(1u << ((t0 >> 30) & 15))));
    }
    for (i = 0; i < 3; i++) {
        uint32_t cv = (vc >> (8 * i)) & 0xFF, ct = (tc >> (8 * i)) & 0xFF, av = vc >> 24;
        c[i] = tfx == 0 ? (ct * cv) >> 7 : tfx == 1 ? ct : ((ct * cv) >> 7) + av;
        if (c[i] > 255) { c[i] = 255; }
        out |= c[i] << (8 * i);
    }
    {
        uint32_t av = vc >> 24, at = tc >> 24;
        c[3] = !tcc ? av : tfx == 0 ? (at * av) >> 7 : tfx == 2 ? at + av : at;
        if (c[3] > 255) { c[3] = 255; }
    }
    return out | c[3] << 24;
}

/* ------------------------------------------------------------------------------------------------ primitives */

static uint32_t vcol(const Vertex *v) {
    return v->r | v->g << 8 | v->b << 16 | (uint32_t)v->a << 24;
}

/* The frame buffer word of a pixel of a span. (The depth is not stored by the fast spans: they only take states
   whose depth test always passes, so the depth they would write is never read again.) */
#define MENU_DST(X) (&sVram[(crb + (((uint32_t)(X) >> 6) << 11) + off[(X) & 63]) & 0xFFFFF])

/* The blend of one texel over the destination, Cs * As >> 7 + Cd * (128 - As) >> 7, which is the GS's
   (Cs - Cd) * As >> 7 + Cd to within a bit and keeps every term non-negative. (That matters: LLVM 21's PPC
   backend miscompiles the subtraction form here, treating the masked channels as non-negative and emitting a
   logical shift, so negative deltas came out as huge numbers.) Only for palettes whose alphas are all <= 0x80:
   then the result cannot leave 0..255, and at 0x80 the formula is exactly Cs. As a macro so the span loops below
   share it without a call a pixel. */
#define MENU_BLEND_BP(X, BP) do { \
    uint32_t bp_ = (BP); \
    uint32_t inv_ = bp_ >> 24; \
    if (inv_ != 128) { /* As != 0 */ \
        uint32_t *cw_ = MENU_DST(X); \
        uint32_t d_ = *cw_; \
        int nr_, ng_, nb_; \
        if (inv_ <= 0x80) { /* As <= 1.0: the pre-multiplied constants, which cannot leave 0..255 */ \
            nr_ = (int)(bp_ & 0xFF) + (((int)(d_ & 0xFF) * (int)inv_) >> 7); \
            ng_ = (int)((bp_ >> 8) & 0xFF) + (((int)((d_ >> 8) & 0xFF) * (int)inv_) >> 7); \
            nb_ = (int)((bp_ >> 16) & 0xFF) + (((int)((d_ >> 16) & 0xFF) * (int)inv_) >> 7); \
        } else { /* As > 1.0: the entry's colour, the subtraction form and a clamp (the GS saturates) */ \
            int a_ = (int)(uint8_t)(128 - inv_); \
            int dr_ = (int)(d_ & 0xFF), dg_ = (int)((d_ >> 8) & 0xFF), db_ = (int)((d_ >> 16) & 0xFF); \
            nr_ = (((int)(bp_ & 0xFF) - dr_) * a_ >> 7) + dr_; \
            ng_ = (((int)((bp_ >> 8) & 0xFF) - dg_) * a_ >> 7) + dg_; \
            nb_ = (((int)((bp_ >> 16) & 0xFF) - db_) * a_ >> 7) + db_; \
            nr_ = nr_ < 0 ? 0 : nr_ > 255 ? 255 : nr_; \
            ng_ = ng_ < 0 ? 0 : ng_ > 255 ? 255 : ng_; \
            nb_ = nb_ < 0 ? 0 : nb_ > 255 ? 255 : nb_; \
        } \
        *cw_ = (uint32_t)nr_ | (uint32_t)ng_ << 8 | (uint32_t)nb_ << 16 | (uint32_t)(128 - inv_) << 24; \
        wrote++; \
    } \
} while (0)

#define MENU_BLEND_TEXEL(X, TI) MENU_BLEND_BP(X, bl[TI])

/* Four texels at once. The menus' pictures are mostly fully opaque (the blend's As is 0x80), and there the
   result is exactly the palette colour: no destination read and no arithmetic, just four stores. The test is
   four table loads and three ORs, so a group that is not all opaque costs little more than before. */
#define MENU_BLEND4(X, T0, T1, T2, T3) do { \
    uint32_t q0_ = bl[T0], q1_ = bl[T1], q2_ = bl[T2], q3_ = bl[T3]; \
    uint32_t qt_ = q0_ | q1_ | q2_ | q3_; \
    if ((qt_ >> 24) == 0) { \
        *MENU_DST(X) = q0_ | 0x80000000u; \
        *MENU_DST((X) + 1) = q1_ | 0x80000000u; \
        *MENU_DST((X) + 2) = q2_ | 0x80000000u; \
        *MENU_DST((X) + 3) = q3_ | 0x80000000u; \
        wrote += 4; \
    } else if (((q0_ & q1_ & q2_ & q3_) >> 24) != 0x80) { \
        MENU_BLEND_BP(X, q0_); \
        MENU_BLEND_BP((X) + 1, q1_); \
        MENU_BLEND_BP((X) + 2, q2_); \
        MENU_BLEND_BP((X) + 3, q3_); \
    } \
} while (0)

/* Eight pixels at once, at one 8-pixel group of the GS's page swizzle. In every page row the words of a group
   sit at the fixed offsets 0, 1, 4, 5, 8, 9, 12, 13 from the group's base (only the base moves with the row and
   the group), so the destination is computed once for eight pixels instead of once for each. The menus' pictures
   are mostly fully opaque, and there the result is exactly the palette colour: eight stores, no destination read,
   no arithmetic. An all-transparent group (the wide margins) costs the eight table loads and one branch. */
#define MENU_DST8(C, O, X) (&sVram[((C) + (((uint32_t)(X) >> 6) << 11) + (O)[((uint32_t)(X) & 63u) & ~7u]) & 0xFFFFFu])

#define MENU_BLEND_AT(DP, BP) do {\
    uint32_t bp_ = (BP);\
    uint32_t inv_ = bp_ >> 24;\
    if (inv_ != 128) { /* As != 0 */\
        uint32_t *dp_ = (DP);\
        uint32_t dv_ = *dp_;\
        int nr_, ng_, nb_;\
        if (inv_ <= 0x80) {\
            nr_ = (int)(bp_ & 0xFF) + (((int)(dv_ & 0xFF) * (int)inv_) >> 7);\
            ng_ = (int)((bp_ >> 8) & 0xFF) + (((int)((dv_ >> 8) & 0xFF) * (int)inv_) >> 7);\
            nb_ = (int)((bp_ >> 16) & 0xFF) + (((int)((dv_ >> 16) & 0xFF) * (int)inv_) >> 7);\
        } else {\
            int a_ = (int)(uint8_t)(128 - inv_);\
            int dr_ = (int)(dv_ & 0xFF), dg_ = (int)((dv_ >> 8) & 0xFF), db_ = (int)((dv_ >> 16) & 0xFF);\
            nr_ = (((int)(bp_ & 0xFF) - dr_) * a_ >> 7) + dr_;\
            ng_ = (((int)((bp_ >> 8) & 0xFF) - dg_) * a_ >> 7) + dg_;\
            nb_ = (((int)((bp_ >> 16) & 0xFF) - db_) * a_ >> 7) + db_;\
            nr_ = nr_ < 0 ? 0 : nr_ > 255 ? 255 : nr_;\
            ng_ = ng_ < 0 ? 0 : ng_ > 255 ? 255 : ng_;\
            nb_ = nb_ < 0 ? 0 : nb_ > 255 ? 255 : nb_;\
        }\
        *dp_ = (uint32_t)nr_ | (uint32_t)ng_ << 8 | (uint32_t)nb_ << 16 | (uint32_t)(128 - inv_) << 24;\
        wrote++;\
    }\
} while (0)

/* The scalar form of menu_blend8_vec's eight pixels. The vector path needs a 16-byte-aligned destination,
   which the GS page layout does not give every scanline (see menu_blend8_vec); this form reads the exact
   words it writes. It is also what test_blend=1 forces for an A/B on hardware. */
static __attribute__((noinline)) void menu_blend8_scalar(uint32_t *d, const uint32_t *q)
{
    unsigned wrote = 0; /* MENU_BLEND_AT counts its writes; the caller counts the group itself */

    MENU_BLEND_AT(d + 0, q[0]);
    MENU_BLEND_AT(d + 1, q[1]);
    MENU_BLEND_AT(d + 4, q[2]);
    MENU_BLEND_AT(d + 5, q[3]);
    MENU_BLEND_AT(d + 8, q[4]);
    MENU_BLEND_AT(d + 9, q[5]);
    MENU_BLEND_AT(d + 12, q[6]);
    MENU_BLEND_AT(d + 13, q[7]);
}

/* Eight pixels at once, the PPU's vector unit. The destination words of a group sit at offsets 0, 1, 4, 5,
   8, 9, 12, 13 from the group's base; four of them are two adjacent words in each of two 16-byte halves.
   A 32-bit word is R | G << 8 | B << 16 | A << 24, which big-endian stores as the bytes A, B, G, R, so the
   channel gathers below take the low byte of each 16-bit lane after selecting the right byte pair. The
   multiply is 16-bit: every channel and the inverse alpha are <= 255, and q.rgb + d.rgb * inv >> 7 is a
   convex combination, so nothing overflows. Only for inverse alphas <= 0x80 (the pre-multiplied constants);
   entries above alpha 1.0 keep the scalar subtraction form. */
static inline v16u8 menu_quad(v16u8 a, v16u8 b)
{
    return __builtin_shufflevector(a, b, 0,1,2,3,4,5,6,7, 16,17,18,19,20,21,22,23);
}

static inline void menu_blend4_vec(uint32_t *d, const uint32_t *q)
{
    v16u8 zero = (v16u8){0};
    v16u8 w = menu_quad(*(const v16u8 *)(const void *)&d[0], *(const v16u8 *)(const void *)&d[4]);
    v16u8 qw = *(const v16u8 *)(const void *)q;
    v8u16 drg = (v8u16)__builtin_shufflevector(zero, w,
                                               0,19, 0,23, 0,27, 0,31,
                                               0,18, 0,22, 0,26, 0,30);
    v8u16 dba = (v8u16)__builtin_shufflevector(zero, w,
                                               0,17, 0,21, 0,25, 0,29,
                                               0,16, 0,20, 0,24, 0,28);
    v8u16 qrg = (v8u16)__builtin_shufflevector(zero, qw,
                                               0,19, 0,23, 0,27, 0,31,
                                               0,18, 0,22, 0,26, 0,30);
    v8u16 qba = (v8u16)__builtin_shufflevector(zero, qw,
                                               0,17, 0,21, 0,25, 0,29,
                                               0,16, 0,20, 0,24, 0,28);
    v8u16 inv = (v8u16)__builtin_shufflevector(zero, qw,
                                               0,16, 0,20, 0,24, 0,28,
                                               0,16, 0,20, 0,24, 0,28);
    v8u16 org = qrg + (((drg * inv) >> 7));
    v8u16 ob = qba + (((dba * inv) >> 7));
    v8u16 alpha = (v8u16){128u,128u,128u,128u,128u,128u,128u,128u} - inv;
    v16u8 out;

    /* A fully transparent texel (inverse alpha 128) leaves the destination word alone, alpha included;
       the scalar path skips it. Every other texel stores its own alpha, 128 - inverse. */
    {
        v8u16 dalpha = __builtin_shufflevector(dba, dba, 4,5,6,7, 4,5,6,7);
        v8u16 clear = (inv == (v8u16){128u,128u,128u,128u,128u,128u,128u,128u});

        alpha = (alpha & ~clear) | (dalpha & clear);
    }
    ob = (v8u16)__builtin_shufflevector((v16u8)ob, (v16u8)alpha,
                                        0,1,2,3,4,5,6,7, 16,17,18,19,20,21,22,23);
    out = __builtin_shufflevector((v16u8)ob, (v16u8)org,
                                  9,1,25,17, 11,3,27,19, 13,5,29,21, 15,7,31,23);
    {
        v2u64 o64 = (v2u64)out;

        *(uint64_t *)(void *)&d[0] = o64[0];
        *(uint64_t *)(void *)&d[4] = o64[1];
    }
}

static inline void menu_blend8_vec(uint32_t *d, const uint32_t *q)
{
    /* The GS page layout puts an 8-pixel group at word offset 0, 16, 32 or 48 on even scanlines, but at
       2, 18, 34 or 50 on odd ones: 16-byte aligned on even rows, only 8-byte aligned on odd rows. The vector
       loads below are lvx, which reads the 16-byte block containing the address; on an odd row that block
       starts at the row above, so the blend would use the wrong destination (the title's banner showed as
       alternating lines). Take the scalar form when the destination is not 16-byte aligned. test_blend=2
       forces the vector form anyway, to reproduce the bug on hardware. */
    if (gsBlendMode == 1 || (gsBlendMode != 2 && ((uintptr_t)d & 15u) != 0)) {
        menu_blend8_scalar(d, q);
        return;
    }
    menu_blend4_vec(d, q);
    menu_blend4_vec(d + 8, q + 4);
}

/* The menus' blends four pixels at a time. The scalar form below is what the PS3 uses when a group has an
   entry above alpha 1.0 (the vector unit's form cannot express the subtraction-and-clamp case). */
#define MENU_BLEND8_MIXED(D, Q0, Q1, Q2, Q3, Q4, Q5, Q6, Q7) do { \
    MENU_BLEND_AT((D) + 0, (Q0)); \
    MENU_BLEND_AT((D) + 1, (Q1)); \
    MENU_BLEND_AT((D) + 4, (Q2)); \
    MENU_BLEND_AT((D) + 5, (Q3)); \
    MENU_BLEND_AT((D) + 8, (Q4)); \
    MENU_BLEND_AT((D) + 9, (Q5)); \
    MENU_BLEND_AT((D) + 12, (Q6)); \
    MENU_BLEND_AT((D) + 13, (Q7)); \
} while (0)

#define MENU_BLEND8(D, I0, I1, I2, I3, I4, I5, I6, I7) do {\
    uint32_t *d_ = (D);\
    uint32_t q0_ = bl[I0], q1_ = bl[I1], q2_ = bl[I2], q3_ = bl[I3];\
    uint32_t q4_ = bl[I4], q5_ = bl[I5], q6_ = bl[I6], q7_ = bl[I7];\
    uint32_t qt_ = q0_ | q1_ | q2_ | q3_ | q4_ | q5_ | q6_ | q7_;\
    if ((qt_ >> 24) == 0) { /* all eight fully opaque: the palette colours */\
        d_[0] = q0_ | 0x80000000u;\
        d_[1] = q1_ | 0x80000000u;\
        d_[4] = q2_ | 0x80000000u;\
        d_[5] = q3_ | 0x80000000u;\
        d_[8] = q4_ | 0x80000000u;\
        d_[9] = q5_ | 0x80000000u;\
        d_[12] = q6_ | 0x80000000u;\
        d_[13] = q7_ | 0x80000000u;\
        wrote += 8;\
    } else if (((q0_ & q1_ & q2_ & q3_ & q4_ & q5_ & q6_ & q7_) >> 24) != 0x80) { /* not all transparent */\
        if ((qt_ >> 24) <= 0x80) { \
            uint32_t qv_[8] __attribute__((aligned(16))) = { q0_, q1_, q2_, q3_, q4_, q5_, q6_, q7_ }; \
            menu_blend8_vec(d_, qv_); \
            wrote += 8; \
        } else { \
            MENU_BLEND8_MIXED(d_, q0_, q1_, q2_, q3_, q4_, q5_, q6_, q7_); \
        } \
    }\
} while (0)
/* The byte-wise average of two packed RGBA words (no carry between channels). */
#define MENU_AVG2(A, B) (((((A) ^ (B)) & 0xFEFEFEFEu) >> 1) + ((A) & (B)))

/* Eight pixels at once from two texel rows, the rows averaged: the Flash art's two-row colour dither (meant
   for the PS2's 16-bit output) would otherwise stay visible as bands at 720p. */
#define MENU_BLEND8_AVG(D, A0, A1, A2, A3, A4, A5, A6, A7, B0, B1, B2, B3, B4, B5, B6, B7) do { \
    uint32_t *d_ = (D); \
    uint32_t q0_ = MENU_AVG2(bl[A0], bl[B0]), q1_ = MENU_AVG2(bl[A1], bl[B1]); \
    uint32_t q2_ = MENU_AVG2(bl[A2], bl[B2]), q3_ = MENU_AVG2(bl[A3], bl[B3]); \
    uint32_t q4_ = MENU_AVG2(bl[A4], bl[B4]), q5_ = MENU_AVG2(bl[A5], bl[B5]); \
    uint32_t q6_ = MENU_AVG2(bl[A6], bl[B6]), q7_ = MENU_AVG2(bl[A7], bl[B7]); \
    uint32_t qt_ = q0_ | q1_ | q2_ | q3_ | q4_ | q5_ | q6_ | q7_; \
    if ((qt_ >> 24) == 0) { \
        d_[0] = q0_ | 0x80000000u; d_[1] = q1_ | 0x80000000u; \
        d_[4] = q2_ | 0x80000000u; d_[5] = q3_ | 0x80000000u; \
        d_[8] = q4_ | 0x80000000u; d_[9] = q5_ | 0x80000000u; \
        d_[12] = q6_ | 0x80000000u; d_[13] = q7_ | 0x80000000u; \
        wrote += 8; \
    } else if ((qt_ >> 24) <= 0x80) { \
        if (((q0_ & q1_ & q2_ & q3_ & q4_ & q5_ & q6_ & q7_) >> 24) != 0x80) { \
            uint32_t qv_[8] __attribute__((aligned(16))) = { q0_, q1_, q2_, q3_, q4_, q5_, q6_, q7_ }; \
            menu_blend8_vec(d_, qv_); \
            wrote += 8; \
        } \
    } else { \
        MENU_BLEND8_MIXED(d_, q0_, q1_, q2_, q3_, q4_, q5_, q6_, q7_); \
    } \
} while (0)

/* Temporary: check the vector blend against the scalar reference on random premultiplied groups, so a
   mis-shuffled lane shows up in the boot log instead of as a colour bug in a captured frame. */
void Gs_MenuBlendSelfTest(void)
{
    static const int off[8] = { 0, 1, 4, 5, 8, 9, 12, 13 };
    uint32_t rng = 0x9E3779B9u;
    int iter, bad_aligned = 0, bad_unaligned = 0, shown = 0;

    for (iter = 0; iter < 20000; iter++) {
        uint32_t q[8] __attribute__((aligned(16)));
        uint32_t d0[16], dv[18] __attribute__((aligned(16))) = { 0 }, ds[16] __attribute__((aligned(16)));
        int i, k, wrote = 0;

        for (i = 0; i < 8; i++) {
            uint32_t a, b;
            uint32_t as1, as2, c1, c2;

            rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; a = rng;
            rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; b = rng;
            as1 = (a >> 24) % 129u;
            as2 = (b >> 24) % 129u;
            c1 = (((a & 0xFFu) * as1) >> 7) | (((((a >> 8) & 0xFFu) * as1) >> 7) << 8) |
                 (((((a >> 16) & 0xFFu) * as1) >> 7) << 16) | ((128u - as1) << 24);
            c2 = (((b & 0xFFu) * as2) >> 7) | (((((b >> 8) & 0xFFu) * as2) >> 7) << 8) |
                 (((((b >> 16) & 0xFFu) * as2) >> 7) << 16) | ((128u - as2) << 24);
            q[i] = (iter & 1) ? MENU_AVG2(c1, c2) : c1;
        }
        for (i = 0; i < 16; i++) {
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            d0[i] = rng;
        }
        memcpy(dv, d0, sizeof(d0));
        memcpy(ds, d0, sizeof(d0));
        MENU_BLEND8_MIXED(ds, q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7]);
        menu_blend8_vec(dv, q);
        for (k = 0; k < 8; k++) {
            if (dv[off[k]] != ds[off[k]]) {
                bad_aligned++;
                if (shown < 8) {
                    fprintf(stderr, "blend selftest mismatch (aligned) iter=%d pixel=%d q=%08x d=%08x scalar=%08x vector=%08x\n",
                            iter, k, q[k], d0[off[k]], ds[off[k]], dv[off[k]]);
                    shown++;
                }
            }
        }
        /* The GS's odd scanlines put the same group at a word offset of 2 mod 4: 8-byte aligned, not 16.
           Run the production entry there too, so a regression in its alignment check shows up here rather
           than as alternating lines on the title. test_blend=2 forces the vector form and reproduces them. */
        for (k = 0; k < 8; k++) {
            dv[2 + off[k]] = d0[off[k]];
        }
        menu_blend8_vec(dv + 2, q);
        for (k = 0; k < 8; k++) {
            if (dv[2 + off[k]] != ds[off[k]]) {
                bad_unaligned++;
                if (shown < 8) {
                    fprintf(stderr, "blend selftest mismatch (unaligned) iter=%d pixel=%d q=%08x d=%08x scalar=%08x vector=%08x\n",
                            iter, k, q[k], d0[off[k]], ds[off[k]], dv[2 + off[k]]);
                    shown++;
                }
            }
        }
    }
    fprintf(stderr, "blend selftest: %d mismatches in 20000 groups\n", bad_aligned);
    fprintf(stderr, "blend selftest unaligned: %d mismatches in 20000 groups\n", bad_unaligned);
    fflush(stderr);
}

/* Eight pixels at once from a table of already-averaged colours (menu_span_box's per-scanline table): the same
   blend as MENU_BLEND8, one lookup a pixel. */
#define MENU_BLEND8_TAB(D, T, I0, I1, I2, I3, I4, I5, I6, I7) do { \
    uint32_t *d_ = (D); \
    uint32_t q0_ = (T)[I0], q1_ = (T)[I1], q2_ = (T)[I2], q3_ = (T)[I3]; \
    uint32_t q4_ = (T)[I4], q5_ = (T)[I5], q6_ = (T)[I6], q7_ = (T)[I7]; \
    uint32_t qt_ = q0_ | q1_ | q2_ | q3_ | q4_ | q5_ | q6_ | q7_; \
    if ((qt_ >> 24) == 0) { \
        d_[0] = q0_ | 0x80000000u; d_[1] = q1_ | 0x80000000u; \
        d_[4] = q2_ | 0x80000000u; d_[5] = q3_ | 0x80000000u; \
        d_[8] = q4_ | 0x80000000u; d_[9] = q5_ | 0x80000000u; \
        d_[12] = q6_ | 0x80000000u; d_[13] = q7_ | 0x80000000u; \
        wrote += 8; \
    } else { \
        MENU_BLEND8_MIXED(d_, q0_, q1_, q2_, q3_, q4_, q5_, q6_, q7_); \
    } \
} while (0)

/* The state of a sprite's pixels, hoisted out of draw_sprite_fast so its loop can keep it in registers. */
typedef struct {
    const uint8_t *idx;
    const uint32_t *pal;
    const uint32_t *bl; /* a white sprite's blend constants (see MenuSpan) */
    const uint16_t *rowmin, *rowmax; /* per row: the first and last texel that is not fully transparent */
    uint32_t tw, th, twm, thm;
    uint32_t wms, wmt, minu, maxu, minv, maxv;
    uint32_t tfx, tcc, col;
    int white; /* the menus' state: flat white, TFX = 0 with TCC = 1, clamp addressing (alphas above 0x80 blend
                  with the subtraction form and a clamp) */
    int zwrite;
    int ufree; /* the sprite's span stays inside the texture's u range (the same on every row) */
    int bilinear; /* TEX1 asks for linear filtering: the Flash quads' dithered gradients need it */
    int alpha_hi; /* a palette entry above alpha 1.0: the box's average cannot pre-multiply it */
    uint32_t zval;
} SprSpan;

/* Four palette entries at the corners of a texel cell, weighted by the texture coordinate's fractions. The
   entries are the fast path's pre-multiplied blend constants (fasttex_palette), so filtering them filters
   colour * alpha; the caller then blends the result with the same formula as a nearest sample. */
static inline uint32_t bilin4(uint32_t c00, uint32_t c10, uint32_t c01, uint32_t c11, int fx, int fy) {
    int w00 = (256 - fx) * (256 - fy), w10 = fx * (256 - fy);
    int w01 = (256 - fx) * fy, w11 = fx * fy;
    uint32_t out = 0;
    int s;

    for (s = 0; s < 32; s += 8) {
        int v = (int)((c00 >> s) & 0xFF) * w00 + (int)((c10 >> s) & 0xFF) * w10 +
                (int)((c01 >> s) & 0xFF) * w01 + (int)((c11 >> s) & 0xFF) * w11;

        out |= (uint32_t)((v + 32768) >> 16) << s;
    }
    return out;
}

/* One scanline of a fast sprite: u runs along x, v is fixed for the row, the colour is the sprite's (flat) vertex
   colour, and the texture is modulated by it and blended as the triangle path does. */
static __attribute__((noinline)) unsigned sprite_span(const SprSpan *s, uint32_t crb, uint32_t zrb,
                                                      const uint16_t *off, const uint16_t *offz,
                                                      int xa, int xb, int64_t ur, int64_t vf, int64_t ufx) {
    const uint8_t *idx = s->idx;
    const uint32_t *pal = s->pal, *bl = s->bl;
    uint32_t tw = s->tw, th = s->th, twm = s->twm, thm = s->thm;
    uint32_t wms = s->wms, wmt = s->wmt, minu = s->minu, maxu = s->maxu, minv = s->minv, maxv = s->maxv;
    uint32_t tfx = s->tfx, tcc = s->tcc, col = s->col, zval = s->zval;
    uint32_t cr = col & 0xFF, cg = (col >> 8) & 0xFF, cb = (col >> 16) & 0xFF, ca = col >> 24;
    int zwrite = s->zwrite;
    unsigned wrote = 0;
    int x;

    if (s->white) {
        /* The menus' sprites: the flat colour is the GS's white, so the texel is the source colour and its alpha
           the source alpha, and the blend's constants are already in bl. The depth is not stored: draw_sprite_fast
           only takes states whose depth test always passes, so it would never be read again. */
        int vv = (int)(vf >> 36);

        int ufree = s->ufree && vv >= 0 && vv < (int)th;

        if (s->bilinear) {
            /* The Flash quads: TEX1's linear filter over a dithered source (the PS2 GS smoothed the bands).
               v is fixed for the row, so its weights are hoisted; u's fraction changes every pixel. */
            int fy = (int)((vf >> 28) & 0xFF);
            int v0 = vv < 0 ? 0 : vv >= (int)th ? (int)th - 1 : vv;
            int v1 = v0 + 1 < (int)th ? v0 + 1 : v0;
            uint32_t rb0 = (uint32_t)v0 * tw, rb1 = (uint32_t)v1 * tw;

            if (vv < 0) {
                /* The GS clamps the sample coordinate to the texture edge, so a negative v samples row 0
                   exactly, not row 0 blended with row 1. */
                fy = 0;
            }
            /* The Flash art is stored with a two-row colour dither (for the PS2's 16-bit output). With u at
               an integer texel (the menus' 1:1 horizontal mapping) and fy near 0, linear sampling still takes
               single texel rows, so the dither stays visible as bands at 720p. Average the two rows instead:
               a half-texel vertical box, which is also the right filter for the quads' 8/7 vertical squeeze.
               It is cheaper than the four-tap sample, and the horizontal mapping is 1:1 so nothing is lost. */
            if (((ur >> 28) & 0xFF) == 0 && (ufx & (((int64_t)1 << 36) - 1)) == 0) {
                int uu = (int)(ur >> 36);

                if (!s->alpha_hi && uu >= 0 && uu + (xb - xa) <= (int)tw) {
                    /* The whole span inside one texture row and no entry above alpha 1.0: eight pixels at a
                       time, the two rows averaged. */
                    uint32_t ti = rb0 + (uint32_t)uu, tj = rb1 + (uint32_t)uu;

                    x = xa;
                    for (; x < xb && (x & 7) != 0; x++, ti++, tj++) {
                        MENU_BLEND_BP(x, MENU_AVG2(bl[idx[ti]], bl[idx[tj]]));
                    }
                    for (; x + 7 < xb; x += 8, ti += 8, tj += 8) {
                        MENU_BLEND8_AVG(MENU_DST8(crb, off, x), idx[ti], idx[ti + 1], idx[ti + 2], idx[ti + 3],
                                        idx[ti + 4], idx[ti + 5], idx[ti + 6], idx[ti + 7],
                                        idx[tj], idx[tj + 1], idx[tj + 2], idx[tj + 3],
                                        idx[tj + 4], idx[tj + 5], idx[tj + 6], idx[tj + 7]);
                    }
                    for (; x < xb; x++, ti++, tj++) {
                        MENU_BLEND_BP(x, MENU_AVG2(bl[idx[ti]], bl[idx[tj]]));
                    }
                    return wrote;
                }
                for (x = xa; x < xb; x++) {
                    int u0 = uu < 0 ? 0 : uu >= (int)tw ? (int)tw - 1 : uu;
                    uint32_t c00 = bl[idx[rb0 + u0]], c01 = bl[idx[rb1 + u0]];
                    uint32_t c;

                    if ((c00 >> 24) > 0x80 || (c01 >> 24) > 0x80) {
                        c = c00;
                    } else {
                        c = (((c00 ^ c01) & 0xFEFEFEFEu) >> 1) + (c00 & c01);
                    }
                    MENU_BLEND_BP(x, c);
                    uu++;
                }
                return wrote;
            }
            for (x = xa; x < xb; x++) {
                int uu = (int)(ur >> 36);
                int fx = (int)((ur >> 28) & 0xFF);
                int u0 = uu < 0 ? 0 : uu >= (int)tw ? (int)tw - 1 : uu;
                int u1 = u0 + 1 < (int)tw ? u0 + 1 : u0;
                uint32_t c00 = bl[idx[rb0 + u0]], c10 = bl[idx[rb0 + u1]];
                uint32_t c01 = bl[idx[rb1 + u0]], c11 = bl[idx[rb1 + u1]];
                uint32_t c;

                if (uu < 0) {
                    fx = 0;
                }
                /* An entry above alpha 1.0 is stored un-premultiplied; blending its neighbours as if it
                   were would ring at the edges. Keep the nearest texel for those pixels only. */
                if ((c00 >> 24) > 0x80 || (c10 >> 24) > 0x80 || (c01 >> 24) > 0x80 || (c11 >> 24) > 0x80) {
                    c = c00;
                } else {
                    c = bilin4(c00, c10, c01, c11, fx, fy);
                }

                MENU_BLEND_BP(x, c);
                ur += ufx;
            }
            return wrote;
        }
        if (ufree && ufx == ((int64_t)1 << 36)) {
            /* A 1:1 copy: u runs with x and v is fixed, so the texture is walked linearly. The row's empty
               margins (the faces' corners) are skipped with two compares. */
            int lo = 0, hi = (int)twm;
            int xa0 = xa, u0 = (int)(ur >> 36);
            uint32_t ti;

            if (s->rowmin != NULL) {
                lo = (int)s->rowmin[vv];
                hi = (int)s->rowmax[vv];
            }
            if (lo > hi) {
                return 0;
            }
            if (lo > u0) {
                xa = xa0 + (lo - u0);
            }
            if (hi < u0 + (xb - 1 - xa0)) {
                xb = xa0 + (hi - u0) + 1;
            }
            if (xa >= xb) {
                return 0;
            }
            ti = (uint32_t)vv * tw + (uint32_t)(u0 + (xa - xa0));

            x = xa;
            for (; x < xb && (x & 7) != 0; x++, ti++) { /* the eight-pixel loop needs x on a group boundary */
                MENU_BLEND_TEXEL(x, idx[ti]);
            }
            for (; x + 7 < xb; x += 8, ti += 8) {
                MENU_BLEND8(MENU_DST8(crb, off, x), idx[ti], idx[ti + 1], idx[ti + 2], idx[ti + 3],
                            idx[ti + 4], idx[ti + 5], idx[ti + 6], idx[ti + 7]);
            }
            for (; x < xb; x++, ti++) {
                MENU_BLEND_TEXEL(x, idx[ti]);
            }
        } else if (ufree) {
            uint32_t vb = (uint32_t)vv * tw;
            /* 16.16 texels: a 32-bit add a pixel instead of a 64-bit one (see menu_span_blend_fast). */
            int32_t su16 = (int32_t)(ur >> 20), sdu = (int32_t)((ufx + (ufx < 0 ? 0xFFFFF : 0)) >> 20);

            x = xa;
            for (; x < xb && (x & 7) != 0; x++) {
                MENU_BLEND_TEXEL(x, idx[vb + ((uint32_t)su16 >> 16)]);
                su16 += sdu;
            }
            for (; x + 7 < xb; x += 8) {
                uint32_t u0 = (uint32_t)su16 >> 16, u1, u2, u3, u4, u5, u6, u7;

                su16 += sdu; u1 = (uint32_t)su16 >> 16;
                su16 += sdu; u2 = (uint32_t)su16 >> 16;
                su16 += sdu; u3 = (uint32_t)su16 >> 16;
                su16 += sdu; u4 = (uint32_t)su16 >> 16;
                su16 += sdu; u5 = (uint32_t)su16 >> 16;
                su16 += sdu; u6 = (uint32_t)su16 >> 16;
                su16 += sdu; u7 = (uint32_t)su16 >> 16;
                su16 += sdu;
                MENU_BLEND8(MENU_DST8(crb, off, x), idx[vb + u0], idx[vb + u1], idx[vb + u2], idx[vb + u3],
                            idx[vb + u4], idx[vb + u5], idx[vb + u6], idx[vb + u7]);
            }
            for (; x < xb; x++) {
                MENU_BLEND_TEXEL(x, idx[vb + ((uint32_t)su16 >> 16)]);
                su16 += sdu;
            }
        } else {
            for (x = xa; x < xb; x++) {
                int uu = (int)(ur >> 36);

                uu = uu < 0 ? 0 : uu >= (int)tw ? (int)tw - 1 : uu;
                MENU_BLEND_TEXEL(x, idx[(uint32_t)vv * tw + (uint32_t)uu]);
                ur += ufx;
            }
        }
        return wrote;
    }
    for (x = xa; x < xb; x++) {
        uint32_t page = ((uint32_t)x >> 6) << 11;
        uint32_t *cw = &sVram[(crb + page + off[x & 63]) & 0xFFFFF];
        int uu = (int)(ur >> 36), vv = (int)(vf >> 36);
        uint32_t tc, sr, sg, sb, sa;

        if (wms == 1) {
            uu = uu < 0 ? 0 : uu >= (int)tw ? (int)tw - 1 : uu;
        } else if (wms == 0) {
            uu &= (int)twm;
        } else if (wms == 2) {
            uu = uu < (int)minu ? (int)minu : uu > (int)maxu ? (int)maxu : uu;
        } else {
            uu = (uu & (int)minu) | (int)maxu;
        }
        if (wmt == 1) {
            vv = vv < 0 ? 0 : vv >= (int)th ? (int)th - 1 : vv;
        } else if (wmt == 0) {
            vv &= (int)thm;
        } else if (wmt == 2) {
            vv = vv < (int)minv ? (int)minv : vv > (int)maxv ? (int)maxv : vv;
        } else {
            vv = (vv & (int)minv) | (int)maxv;
        }
        if (uu < 0) uu = 0; else if (uu >= (int)tw) uu = (int)tw - 1;
        if (vv < 0) vv = 0; else if (vv >= (int)th) vv = (int)th - 1;
        tc = pal[idx[(uint32_t)vv * tw + (uint32_t)uu]];
        {
            uint32_t tr = tc & 0xFF, tg = (tc >> 8) & 0xFF, tb = (tc >> 16) & 0xFF, ta = tc >> 24;

            if (tfx == 0) {
                sr = (tr * cr) >> 7;
                sg = (tg * cg) >> 7;
                sb = (tb * cb) >> 7;
                sa = tcc ? (ta * ca) >> 7 : ca;
            } else if (tfx == 1) {
                sr = tr; sg = tg; sb = tb;
                sa = tcc ? ta : ca;
            } else {
                sr = ((tr * cr) >> 7) + ca;
                sg = ((tg * cg) >> 7) + ca;
                sb = ((tb * cb) >> 7) + ca;
                sa = tcc ? ta + ca : ca;
            }
            if (sr > 255) sr = 255;
            if (sg > 255) sg = 255;
            if (sb > 255) sb = 255;
            if (sa > 255) sa = 255;
        }
        if (sa == 128) {
            *cw = sr | sg << 8 | sb << 16 | sa << 24;
        } else {
            uint32_t d = *cw;
            int dr = (int)(d & 0xFF), dg = (int)((d >> 8) & 0xFF), db = (int)((d >> 16) & 0xFF);
            int nr = (((int)sr - dr) * (int)sa >> 7) + dr;
            int ng = (((int)sg - dg) * (int)sa >> 7) + dg;
            int nb = (((int)sb - db) * (int)sa >> 7) + db;

            *cw = (uint32_t)(nr < 0 ? 0 : nr > 255 ? 255 : nr) |
                  (uint32_t)(ng < 0 ? 0 : ng > 255 ? 255 : ng) << 8 |
                  (uint32_t)(nb < 0 ? 0 : nb > 255 ? 255 : nb) << 16 | sa << 24;
        }
        if (zwrite) {
            sVram[(zrb + page + offz[x & 63]) & 0xFFFFF] = zval;
        }
        wrote++;
        ur += ufx;
    }
    return wrote;
}

/* The fast path for the menus' sprites: the same state as their triangles (draw_triangle_fast), one 8-bit or 4-bit
   texture, and the sprite's own mapping (u along x, v along y). The state is hoisted and the coordinates step by
   fixed-point additions, as there. Returns 0 when the state is not the fast one. */
static int draw_sprite_fast(Target *sf, int ctx, const Vertex *a, const Vertex *b) {
    uint64_t al = gs.alpha[ctx], cl = gs.clamp[ctx];
    const GsTest *td = &gs.testd[ctx];
    const GsZbuf *zd = &gs.zbufd[ctx];
    const GsPrim *pd = &gs.primd;
    const GsTex0 *t0d = &gs.tex0d[ctx];
    const GsFrame *fd = &gs.framed[ctx];
    const GsScissor *sd = &gs.scissord[ctx];
    const GsTex1 *t1d = &gs.tex1d[ctx];
    uint32_t fbp, fbw, zbp, tfx, tcc, tw, th, col, zval;
    FastTex *ft;
    int wms, wmt, minu, maxu, minv, maxv, zwrite;
    float x0, x1, y0, y1;
    int xa, xb, ya, yb, x, y;
    int64_t uf, ufx, vf;

    if (fd->psm != 0 || fd->fbmsk != 0) {
        sFastMiss[7]++;
        return 0;
    }
    if (td->zte) {
        if (td->ztst != 1) {
            sFastMiss[8]++;
            return 0; /* depth test on and always passing */
        }
        if (zd->zpsm != 1) {
            sFastMiss[9]++;
            return 0; /* a 32-bit depth buffer */
        }
        zwrite = zd->zmsk == 0; /* ZBUF.ZMSK: depth tested but not written */
    } else {
        zwrite = 0; /* no depth test: no depth written either */
    }
    if (td->ate) {
        sFastMiss[10]++;
        return 0;
    }
    if (!pd->texture || !pd->fst) {
        sFastMiss[11]++;
        return 0;
    }
    if (!pd->abe || al != 0x44) {
        sFastMiss[12]++;
        return 0;
    }
    {
        uint64_t dt0 = now_ns();
        uint32_t prevSerial = (uint32_t)sDecodeSerial;

        ft = fasttex_get(ctx);
        sProfDecodeNs += now_ns() - dt0;
#if defined(PORT_PS3)
        if (ft != NULL && sTexDumpArmed && (int)sFrame == (int)sTexDumpFrame) {
            fprintf(stderr, "  PRIMTEX prim=%u tex=%u dec=%d\n", sCurPrim, ft->serial,
                    (int)((uint32_t)sDecodeSerial != prevSerial));
            fflush(stderr);
        }
#endif
    }
    if (ft == NULL) {
        sFastMiss[13]++;
        return 0;
    }
    fbp = fd->fbp << 5;
    fbw = fd->fbw;
    zbp = zd->zbp << 5;
    tfx = t0d->tfx;
    tcc = t0d->tcc;
    tw = ft->tw;
    th = ft->th;
    wms = (int)(cl & 3);
    wmt = (int)((cl >> 2) & 3);
    minu = (int)((cl >> 4) & 0x3FF);
    maxu = (int)((cl >> 14) & 0x3FF);
    minv = (int)((cl >> 24) & 0x3FF);
    maxv = (int)((cl >> 34) & 0x3FF);
    col = vcol(b);
    x0 = a->x; x1 = b->x; y0 = a->y; y1 = b->y;
    if (x0 > x1) {
        const Vertex *t = a;
        a = b;
        b = t;
        x0 = a->x;
        x1 = b->x;
    }
    xa = (int)(x0 + 0.9375f);
    xb = (int)(x1 + 0.9375f);
    if (y0 <= y1) {
        ya = (int)(y0 + 0.9375f);
        yb = (int)(y1 + 0.9375f);
    } else {
        ya = (int)(y1 + 0.9375f);
        yb = (int)(y0 + 0.9375f);
    }
    {
        int sx0 = sd->x0, sx1 = sd->x1;
        int sy0 = sd->y0, sy1 = sd->y1;
        if (xa < sx0) xa = sx0;
        if (xb > sx1 + 1) xb = sx1 + 1;
        if (ya < sy0) ya = sy0;
        if (yb > sy1 + 1) yb = sy1 + 1;
        if (xa < 0) xa = 0;
        if (xb > SURF_W) xb = SURF_W;
        if (ya < 0) ya = 0;
        if (yb > SURF_H) yb = SURF_H;
        if (xa >= xb || ya >= yb) {
            return 1;
        }
    }
    uf = (int64_t)(((double)a->u + (x1 != x0 ? (double)(b->u - a->u) * ((double)xa - (double)x0) / ((double)x1 - (double)x0) : 0.0)) * 4294967296.0);
    ufx = (int64_t)((x1 != x0 ? (double)(b->u - a->u) / ((double)x1 - (double)x0) : 0.0) * 4294967296.0);
    zval = b->z;
    {
        SprSpan st;
        unsigned wrote = 0;

        st.idx = ft->idx;
        st.pal = ft->pal;
        st.bl = ft->bl;
        st.rowmin = ft->rowmin;
        st.rowmax = ft->rowmax;
        st.tw = tw;
        st.th = th;
        st.twm = tw - 1;
        st.thm = th - 1;
        st.wms = (uint32_t)wms;
        st.wmt = (uint32_t)wmt;
        st.minu = (uint32_t)minu;
        st.maxu = (uint32_t)maxu;
        st.minv = (uint32_t)minv;
        st.maxv = (uint32_t)maxv;
        st.tfx = tfx;
        st.tcc = tcc;
        st.col = col;
        st.white = (col == 0x80808080u && tfx == 0 && tcc == 1 && wms == 1 && wmt == 1);
        st.zwrite = zwrite;
        st.zval = zval;
        /* u is the same on every row of a sprite: whether the span stays inside the texture is decided once,
           not again for each of its rows (it was four 64-bit multiplies a row). */
        st.ufree = (uf >> 36) >= 0 && (uf >> 36) < (int64_t)tw &&
                   ((uf + ufx * (int64_t)(xb - xa - 1)) >> 36) >= 0 &&
                   ((uf + ufx * (int64_t)(xb - xa - 1)) >> 36) < (int64_t)tw;
        /* The Flash quads set TEX1 = 0x60 (linear magnification and minification) over their dithered
           gradients; nearest sampling turns the dither into the visible bands. A palette entry above alpha
           1.0 cannot be pre-multiplied, so a pixel whose four texels include one keeps the nearest sample
           (sprite_span); everything else is filtered. */
        st.bilinear = t1d->mmag || (t1d->mmin & 1);
        st.alpha_hi = ft->alpha_hi;
        {
        uint64_t sp0 = now_ns();
        for (y = ya; y < yb; y++) {
            uint32_t crb = (fbp + ((uint32_t)y & ~0x1Fu) * fbw) << 6;
            uint32_t zrb = (zbp + ((uint32_t)y & ~0x1Fu) * fbw) << 6;
            const uint16_t *off = sOff32[y & 31], *offz = sOff32Z[y & 31];
            int64_t ur = uf;

            vf = (int64_t)(((double)a->v + (y1 != y0 ? (double)(b->v - a->v) * ((double)y - (double)y0) / ((double)y1 - (double)y0) : 0.0)) * 4294967296.0);
            wrote += sprite_span(&st, crb, zrb, off, offz, xa, xb, ur, vf, ufx);
        }
        sProfSprSpanNs += now_ns() - sp0;
        }
        sf->drawn += wrote;
        sPix[3] += wrote;
    }
    return 1;
}

/* A sprite with no texture and a flat colour: the menus' full-screen rectangle (opaque, which is most of a menu
   frame's pixels) and the fades' blends. The state checks and the page layout are the fast sprite path's; the
   colour is flat, so a pixel is a palette-free blend (or a plain copy) and a store, eight of them sharing one page
   group. With ABE on the blend is the menus' "Cs * As + Cd * (1 - As)"; with ABE off the colour and its alpha byte
   are written as they are, as pixel() does. */
static int draw_sprite_fill(Target *sf, int ctx, const Vertex *a, const Vertex *b) {
    static const uint8_t grp[8] = {0, 1, 4, 5, 8, 9, 12, 13};
    uint64_t al = gs.alpha[ctx];
    const GsTest *td = &gs.testd[ctx];
    const GsZbuf *zd = &gs.zbufd[ctx];
    const GsPrim *pd = &gs.primd;
    const GsFrame *fd = &gs.framed[ctx];
    const GsScissor *sd = &gs.scissord[ctx];
    uint32_t fbp, fbw, zbp, zval, col, sa, inv, cr, cg, cb, w;
    int zwrite, blend;
    float x0, x1, y0, y1;
    int xa, xb, ya, yb, x, y;
    unsigned wrote = 0;

    if (pd->texture) return 0; /* textured: draw_sprite_fast */
    if (pd->fog) return 0;     /* fog */
    if (td->ate) return 0;     /* alpha test */
    blend = pd->abe;
    if (blend && al != 0x44) return 0;
    if (fd->psm != 0 || fd->fbmsk != 0) return 0;
    if (td->zte) {
        if (td->ztst != 1) return 0;
        if (zd->zpsm != 1) return 0;
        zwrite = zd->zmsk == 0;
    } else {
        zwrite = 0;
    }
    /* The colour of the sprite's second vertex, as the general path takes it. */
    col = vcol(b);
    sa = col >> 24;
    if (blend) {
        if (sa == 0 || sa > 0x80) return 0;
        inv = 128 - sa;
        cr = ((col & 0xFF) * sa) >> 7;
        cg = (((col >> 8) & 0xFF) * sa) >> 7;
        cb = (((col >> 16) & 0xFF) * sa) >> 7;
    } else {
        inv = 0;
        cr = col & 0xFF;
        cg = (col >> 8) & 0xFF;
        cb = (col >> 16) & 0xFF;
    }

    x0 = a->x; x1 = b->x; y0 = a->y; y1 = b->y;
    if (x0 > x1) {
        const Vertex *t = a;
        a = b;
        b = t;
        x0 = a->x;
        x1 = b->x;
    }
    xa = (int)(x0 + 0.9375f);
    xb = (int)(x1 + 0.9375f);
    if (y0 <= y1) {
        ya = (int)(y0 + 0.9375f);
        yb = (int)(y1 + 0.9375f);
    } else {
        ya = (int)(y1 + 0.9375f);
        yb = (int)(y0 + 0.9375f);
    }
    {
        int sx0 = sd->x0, sx1 = sd->x1;
        int sy0 = sd->y0, sy1 = sd->y1;
        if (xa < sx0) xa = sx0;
        if (xb > sx1 + 1) xb = sx1 + 1;
        if (ya < sy0) ya = sy0;
        if (yb > sy1 + 1) yb = sy1 + 1;
        if (xa < 0) xa = 0;
        if (xb > SURF_W) xb = SURF_W;
        if (ya < 0) ya = 0;
        if (yb > SURF_H) yb = SURF_H;
        if (xa >= xb || ya >= yb) return 1;
    }
    fbp = fd->fbp << 5;
    fbw = fd->fbw;
    zbp = zd->zbp << 5;
    zval = b->z;
    if (zval > 0xFFFFFFu) zval = 0xFFFFFFu; /* the accepted depth format is 24-bit */
    /* An opaque fill (the clear, and the menus' solid panels) has no destination term: the same word goes to
       every pixel. The blend loop's load and three multiplies were most of a menu frame's fill cost. */
    w = cr | cg << 8 | cb << 16 | sa << 24;
#if defined(PORT_PS3)
    {
    uint64_t ft0 = now_ns();
#endif
    for (y = ya; y < yb; y++) {
        const uint16_t *off = sOff32[y & 31], *offz = sOff32Z[y & 31];
        uint32_t crb = (fbp + ((uint32_t)y & ~0x1Fu) * fbw) << 6;
        uint32_t zrb = (zbp + ((uint32_t)y & ~0x1Fu) * fbw) << 6;

        for (x = xa; x < xb; ) {
            if ((x & 7) == 0 && x + 7 < xb) {
                uint32_t *d = &sVram[(crb + (((uint32_t)x >> 6) << 11) + off[(uint32_t)x & 56u]) & 0xFFFFF];
                unsigned k;

                if (inv == 0) {
                    for (k = 0; k < 8; k++) {
                        d[grp[k]] = w;
                    }
                } else {
                    for (k = 0; k < 8; k++) {
                        uint32_t *dp = d + grp[k];
                        uint32_t dv = *dp;
                        uint32_t nr = cr + (((dv & 0xFF) * inv) >> 7);
                        uint32_t ng = cg + ((((dv >> 8) & 0xFF) * inv) >> 7);
                        uint32_t nb = cb + ((((dv >> 16) & 0xFF) * inv) >> 7);

                        *dp = nr | ng << 8 | nb << 16 | sa << 24;
                    }
                }
                if (zwrite) {
                    for (k = 0; k < 8; k++) {
                        uint32_t xx = (uint32_t)(x + (int)k);
                        sVram[(zrb + ((xx >> 6) << 11) + offz[xx & 63]) & 0xFFFFF] = zval;
                    }
                }
                x += 8;
                wrote += 8;
            } else {
                uint32_t *dp = &sVram[(crb + (((uint32_t)x >> 6) << 11) + off[(uint32_t)x & 63]) & 0xFFFFF];

                if (inv == 0) {
                    *dp = w;
                } else {
                    uint32_t dv = *dp;
                    uint32_t nr = cr + (((dv & 0xFF) * inv) >> 7);
                    uint32_t ng = cg + ((((dv >> 8) & 0xFF) * inv) >> 7);
                    uint32_t nb = cb + ((((dv >> 16) & 0xFF) * inv) >> 7);

                    *dp = nr | ng << 8 | nb << 16 | sa << 24;
                }
                if (zwrite) {
                    sVram[(zrb + (((uint32_t)x >> 6) << 11) + offz[(uint32_t)x & 63]) & 0xFFFFF] = zval;
                }
                x++;
                wrote++;
            }
        }
    }
#if defined(PORT_PS3)
    sProfFillNs += now_ns() - ft0;
    }
#endif
    sf->drawn += wrote;
    sPix[3] += wrote;
    return 1;
}

#if defined(PORT_PS3)
/* A flat colour blended over two whole pages of 64 pixels across: what the game does to its fighters' palettes
   (gfxm_d_c.c ObjDraw_AddClutPass), up to four times a step, drawn or not. pixel()'s arithmetic, once for each value
   a byte can have; pixel by pixel it was some 2 ms of the console's for each. */
static int draw_sprite_pages(Target *sf, int ctx, const Vertex *a, const Vertex *b) {
    uint64_t al = gs.alpha[ctx];
    const GsFrame *fd = &gs.framed[ctx];
    const GsScissor *sd = &gs.scissord[ctx];
    uint32_t col = vcol(b), keep = fd->fbmsk, set = col & 0xFF000000u & ~keep, to[3][256], *w, i, k;
    int c = ((al >> 4) & 3) == 0 ? (int)(col >> 24) : (int)((al >> 32) & 0xFF);

    if (gs.primd.texture || !gs.primd.abe || ((al >> 4) & 3) == 1 || gs.testd[ctx].ate || (gs.testd[ctx].zte && gs.testd[ctx].ztst != 1) ||
        !gs.zbufd[ctx].zmsk || fd->psm != 0 || fd->fbw != 1 || fd->fbp > 510 || sd->x0 != 0 || sd->y0 != 0 || sd->x1 != 63 || sd->y1 != 63 ||
        a->x != 0.0f || a->y != 0.0f || b->x != 64.0f || b->y != 64.0f) {
        return 0;
    }
    for (k = 0; k < 3; k++) {
        int s = (int)((col >> (8 * k)) & 0xFF);

        for (i = 0; i < 256; i++) {
            int d = (int)i, A = (al & 3) == 0 ? s : (al & 3) == 1 ? d : 0, B = ((al >> 2) & 3) == 0 ? s : ((al >> 2) & 3) == 1 ? d : 0;
            int v = (((A - B) * c) >> 7) + (((al >> 6) & 3) == 0 ? s : ((al >> 6) & 3) == 1 ? d : 0);

            to[k][i] = (uint32_t)(v < 0 ? 0 : v > 255 ? 255 : v) << (8 * k) & ~keep;
        }
    }
    w = &sVram[(uint32_t)fd->fbp * 2048];
    for (i = 0; i < 4096; i++) {
        uint32_t d = w[i];

        w[i] = (d & keep) | set | to[0][d & 0xFF] | to[1][(d >> 8) & 0xFF] | to[2][(d >> 16) & 0xFF];
    }
    sf->drawn += 4096;
    sPix[3] += 4096;
    return 1;
}
#endif

static void draw_sprite(Target *sf, int ctx, const Vertex *a, const Vertex *b) {
    float x0 = a->x, x1 = b->x, y0 = a->y, y1 = b->y;
    int xa, xb, ya, yb, x, y;
    uint32_t col = vcol(b);
#if defined(PORT_PS3)
    uint64_t rt0 = now_ns();
    if (sProfSprites == 0) {
        sProfTest = gs.test[ctx];
        sProfAlphaReg = gs.alpha[ctx];
        sProfZbuf = gs.zbuf[ctx];
        sProfFrame = gs.frame[ctx];
        sProfPrim0 = gs.prim;
        sProfTex0 = gs.tex0[ctx];
        sProfClamp = gs.clamp[ctx];
    }
    sProfPrims++;
    sProfSprites++;
    if (sf >= sTargets && sf < sTargets + 16) sProfTarget[sf - sTargets]++;
#endif
#if defined(PORT_PS3)
    if (draw_sprite_fast(sf, ctx, a, b) || draw_sprite_fill(sf, ctx, a, b)) {
        uint64_t dt = now_ns() - rt0;
        sFastSpr++;
        sProfRasterNs += dt;
        sProfSprNs += dt;
        return;
    }
    if (sSlowSpr == 0) {
        sSlow2Test = gs.test[ctx];
        sSlow2Alpha = gs.alpha[ctx];
        sSlow2Zbuf = gs.zbuf[ctx];
        sSlow2Frame = gs.frame[ctx];
        sSlow2Prim = gs.prim;
        sSlow2Tex0 = gs.tex0[ctx];
        sSlow2Clamp = gs.clamp[ctx];
    }
    sSlowSpr++;
#endif

    if (x0 > x1) { const Vertex *t = a; a = b; b = t; x0 = a->x; x1 = b->x; }
    xa = (int)(x0 + 0.9375f); xb = (int)(x1 + 0.9375f);
    if (y0 <= y1) { ya = (int)(y0 + 0.9375f); yb = (int)(y1 + 0.9375f); } else { ya = (int)(y1 + 0.9375f); yb = (int)(y0 + 0.9375f); }
    for (y = ya; y < yb; y++) {
        float fy = y1 != y0 ? ((float)y - y0) / (y1 - y0) : 0.0f;
        for (x = xa; x < xb; x++) {
            float fx = x1 != x0 ? ((float)x - x0) / (x1 - x0) : 0.0f;
            pixel(sf, ctx, x, y, b->z, shade(ctx, col, a->s + (b->s - a->s) * fx, a->t + (b->t - a->t) * fy, b->q,
                                             (int)((float)a->u + (float)(b->u - a->u) * fx), (int)((float)a->v + (float)(b->v - a->v) * fy)));
        }
    }
#if defined(PORT_PS3)
    sProfRasterNs += now_ns() - rt0;
#endif
}

/* One edge of a triangle as a scanline DDA: the edge is e(X, Y) = dx * (Y - py) - dy * (X - px), and q tracks
   floor(C / |dy|) exactly (C is e's constant part at the row's Y, stepped by 16 * dx a row), so a row costs an
   add and a conditional subtract instead of a 64-bit division. A downward edge (dy > 0) bounds the span from the
   right (X <= q), an upward one from the left (X >= -q). */
typedef struct {
    int64_t q, r, dq, dr, den, val, step;
    int kind; /* 0: horizontal edge, 1: upper bound, 2: lower bound */
} TriEdge;

static void tri_edge_init(TriEdge *e, int64_t px, int64_t py, int64_t qx, int64_t qy, int64_t Y0) {
    int64_t dx = qx - px, dy = qy - py;

    if (dy == 0) {
        e->kind = 0;
        e->val = dx * (Y0 - py);
        e->step = dx << 4;
        return;
    }
    e->den = dy > 0 ? dy : -dy;
    {
        int64_t C = dx * (Y0 - py) + dy * px;
        int64_t s = dx << 4; /* C's step per scanline */
        int64_t q0 = C >= 0 ? C / e->den : -((-C + e->den - 1) / e->den);
        int64_t dq = s >= 0 ? s / e->den : -((-s + e->den - 1) / e->den);

        e->q = q0;
        e->r = C - q0 * e->den;
        e->dq = dq;
        e->dr = s - dq * e->den;
    }
    e->kind = dy > 0 ? 1 : 2;
}

/* Steps to the next scanline. Returns 0 when a horizontal edge excludes it. */
static int tri_edge_row(TriEdge *e, int64_t *lo, int64_t *hi, int64_t *hi_r) {
    if (e->kind == 0) {
        e->val += e->step;
        return e->val >= 0;
    }
    e->q += e->dq;
    e->r += e->dr;
    if (e->r >= e->den) {
        e->r -= e->den;
        e->q++;
    }
    if (e->kind == 1) {
        /* q is the edge's X floored; r says whether the edge is on that sample (r = 0) or just past it. The
           last sample inside an open right edge is q - 1 when r = 0, q when the edge lies between samples. */
        if (e->q < *hi || (e->q == *hi && e->r == 0)) {
            *hi = e->q;
            *hi_r = e->r;
        }
    } else if (-e->q > *lo) {
        *lo = -e->q;
    }
    return 1;
}

/* The x range of one scanline's inside: the exact intersection of the three edge half-planes, so the pixel loop
   below tests no edges at all. The sample points are at X = x << 4 (the GS's 1/16-pixel unit). */
static int tri_span(TriEdge *e0, TriEdge *e1, TriEdge *e2, int xa, int xb, int *pxl, int *pxr) {
    int64_t lo = -((int64_t)1 << 40), hi = (int64_t)1 << 40, hi_r = 1;
    int ok0 = tri_edge_row(e0, &lo, &hi, &hi_r), ok1 = tri_edge_row(e1, &lo, &hi, &hi_r),
        ok2 = tri_edge_row(e2, &lo, &hi, &hi_r);
    int xl, xr;

    if (!(ok0 && ok1 && ok2)) {
        return 0;
    }
    xl = (int)((lo + 15) >> 4);
    /* A right edge is open (a sample exactly on it belongs to the triangle on its right), but a sample to the
       left of it is this triangle's even when the edge is only a fraction of a unit past the sample. Flooring
       the edge and dropping the sample at the floor left a dot at every crossing of a 16-unit boundary. */
    xr = (int)((hi - (hi_r == 0 ? 1 : 0)) >> 4);
    if (xl < xa) xl = xa;
    if (xr > xb) xr = xb;
    if (xl > xr) {
        return 0;
    }
    *pxl = xl;
    *pxr = xr;
    return 1;
}

/* ---- The pixel loops of the fast paths, as functions of their own.
   draw_triangle_fast and draw_sprite_fast each hoist a dozen pieces of GS state and also hold every other
   triangle's state; llc gave up on the register allocation of their inner loops and spilled the texture
   coordinates, the cache pointers and the pixel x to the stack (a store and a load each, every pixel: 158 ns a
   pixel in the menus). These small functions get the loop state into registers instead. */

/* The state a menu triangle's spans share: one decoded paletted texture, the per-pixel UV steps (36 bits of
   fraction) and whether the texture repeats. The row's own parts (the frame buffer base, the swizzle row, the x
   range and the starting coordinates) are the span's arguments. */
typedef struct {
    const uint8_t *idx;
    const uint32_t *pal; /* the palette entries: the opaque span's colours */
    const uint32_t *bl;  /* the fast blend's constants: Cs * As >> 7 a channel, 128 - As in the top byte */
    const uint16_t *rowmin, *rowmax; /* per row: the first and last texel that is not fully transparent */
    uint32_t twlog, twm, thm;
    int repeat;
    int bilin; /* TEX1 asks for linear filtering: the Flash art's two-row dither must be averaged away */
    int64_t ufx, vfx;
} MenuSpan;

/* A per-triangle copy of the fast blend's constants for a flat colour that is not the GS's white: the source is
   the texel modulated by it (TFX = 0) and its alpha scaled by the colour's alpha (TCC = 1). */
static void menu_mod_table(uint32_t *dst, const uint32_t *pal, uint32_t col) {
    uint32_t cr = col & 0xFF, cg = (col >> 8) & 0xFF, cb = (col >> 16) & 0xFF, ca = col >> 24;
    unsigned i;

    for (i = 0; i < 256; i++) {
        uint32_t c = pal[i], ta = c >> 24;
        uint32_t a = (ta * ca) >> 7;
        uint32_t r = ((c & 0xFF) * cr) >> 7, g = (((c >> 8) & 0xFF) * cg) >> 7,
                 b = (((c >> 16) & 0xFF) * cb) >> 7;

        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;
        if (a > 0x80) a = 0x80;
        dst[i] = ((r * a) >> 7) | (((g * a) >> 7) << 8) | (((b * a) >> 7) << 16) | ((128 - a) << 24);
    }
}

/* One scanline of a menu triangle whose palette is all opaque: the source colour is the palette entry and the
   blend is a copy, so a pixel is a texture lookup and a store. */
static unsigned menu_span_box(const MenuSpan *ms, uint32_t crb, const uint16_t *off, int xl, int xr,
                              int uvfree, int64_t ur, int64_t vr);

static __attribute__((noinline)) unsigned menu_span_opaque(const MenuSpan *ms, uint32_t crb, const uint16_t *off,
                                                           int xl, int xr, int uvfree, int64_t ur, int64_t vr) {
    const uint8_t *idx = ms->idx;
    const uint32_t *pal = ms->pal;
    uint32_t twlog = ms->twlog, twm = ms->twm, thm = ms->thm;
    int64_t ufx = ms->ufx, vfx = ms->vfx;
    /* u is 16.16 texels here, as in menu_span_blend_fast: a 32-bit add a pixel. */
    int32_t u16 = (int32_t)(ur >> 20), du = (int32_t)((ufx + (ufx < 0 ? 0xFFFFF : 0)) >> 20);
    unsigned wrote = 0;
    int x;

    if (ms->bilin && ms->vfx == 0) {
        return menu_span_box(ms, crb, off, xl, xr, uvfree, ur, vr);
    }
    if (ms->repeat) {
        if (vfx == 0) { /* horizontal spans (the menus' panels): v is fixed, so its texel row is hoisted */
            uint32_t vbase = ((uint32_t)(vr >> 36) & thm) << twlog;
            int u0 = (int)(u16 >> 16);

            if (ufx == ((int64_t)1 << 36) && u0 >= 0 && u0 + (xr - xl) <= (int)twm) {
                /* A repeating texture mapped one texel per pixel, with the span inside one row: no mask
                   needed (the menus' background tiles). */
                uint32_t ti = vbase + (uint32_t)u0;

                x = xl;
                for (; x <= xr && (x & 7) != 0; x++, ti++) {
                    *MENU_DST(x) = pal[idx[ti]];
                    wrote++;
                }
                for (; x + 7 <= xr; x += 8, ti += 8) {
                    uint32_t *d = MENU_DST8(crb, off, x);

                    d[0] = pal[idx[ti]];
                    d[1] = pal[idx[ti + 1]];
                    d[4] = pal[idx[ti + 2]];
                    d[5] = pal[idx[ti + 3]];
                    d[8] = pal[idx[ti + 4]];
                    d[9] = pal[idx[ti + 5]];
                    d[12] = pal[idx[ti + 6]];
                    d[13] = pal[idx[ti + 7]];
                    wrote += 8;
                }
                for (; x <= xr; x++, ti++) {
                    *MENU_DST(x) = pal[idx[ti]];
                    wrote++;
                }
            } else {
                x = xl;
                for (; x <= xr && (x & 7) != 0; x++) {
                    *MENU_DST(x) = pal[idx[vbase + (((uint32_t)u16 >> 16) & twm)]];
                    u16 += du;
                    wrote++;
                }
                for (; x + 7 <= xr; x += 8) {
                    uint32_t u0_ = ((uint32_t)u16 >> 16) & twm, u1_, u2_, u3_, u4_, u5_, u6_, u7_;
                    uint32_t *d;

                    u16 += du; u1_ = ((uint32_t)u16 >> 16) & twm;
                    u16 += du; u2_ = ((uint32_t)u16 >> 16) & twm;
                    u16 += du; u3_ = ((uint32_t)u16 >> 16) & twm;
                    u16 += du; u4_ = ((uint32_t)u16 >> 16) & twm;
                    u16 += du; u5_ = ((uint32_t)u16 >> 16) & twm;
                    u16 += du; u6_ = ((uint32_t)u16 >> 16) & twm;
                    u16 += du; u7_ = ((uint32_t)u16 >> 16) & twm;
                    u16 += du;
                    d = MENU_DST8(crb, off, x);
                    d[0] = pal[idx[vbase + u0_]];
                    d[1] = pal[idx[vbase + u1_]];
                    d[4] = pal[idx[vbase + u2_]];
                    d[5] = pal[idx[vbase + u3_]];
                    d[8] = pal[idx[vbase + u4_]];
                    d[9] = pal[idx[vbase + u5_]];
                    d[12] = pal[idx[vbase + u6_]];
                    d[13] = pal[idx[vbase + u7_]];
                    wrote += 8;
                }
                for (; x <= xr; x++) {
                    *MENU_DST(x) = pal[idx[vbase + (((uint32_t)u16 >> 16) & twm)]];
                    u16 += du;
                    wrote++;
                }
            }
        } else {
            for (x = xl; x <= xr; x++) {
                uint32_t uu = (uint32_t)(ur >> 36) & twm, vv = (uint32_t)(vr >> 36) & thm;

                *MENU_DST(x) = pal[idx[(vv << twlog) + uu]];
                ur += ufx;
                vr += vfx;
                wrote++;
            }
        }
    } else if (uvfree && ufx == ((int64_t)1 << 36) && vfx == 0) {
        /* A 1:1 copy: u runs with x and v is fixed, so the texture is walked linearly. */
        uint32_t ti = ((uint32_t)(vr >> 36) << twlog) + (uint32_t)(ur >> 36);

        x = xl;
        for (; x <= xr && (x & 7) != 0; x++, ti++) {
            *MENU_DST(x) = pal[idx[ti]];
            wrote++;
        }
        for (; x + 7 <= xr; x += 8, ti += 8) {
            uint32_t *d = MENU_DST8(crb, off, x);

            d[0] = pal[idx[ti]];
            d[1] = pal[idx[ti + 1]];
            d[4] = pal[idx[ti + 2]];
            d[5] = pal[idx[ti + 3]];
            d[8] = pal[idx[ti + 4]];
            d[9] = pal[idx[ti + 5]];
            d[12] = pal[idx[ti + 6]];
            d[13] = pal[idx[ti + 7]];
            wrote += 8;
        }
        for (; x <= xr; x++, ti++) {
            *MENU_DST(x) = pal[idx[ti]];
            wrote++;
        }
    } else if (uvfree && vfx == 0) {
        uint32_t vbase = (uint32_t)(vr >> 36) << twlog;

        x = xl;
        for (; x <= xr && (x & 7) != 0; x++) {
            *MENU_DST(x) = pal[idx[vbase + ((uint32_t)u16 >> 16)]];
            u16 += du;
            wrote++;
        }
        for (; x + 7 <= xr; x += 8) {
            uint32_t u0_ = (uint32_t)u16 >> 16, u1_, u2_, u3_, u4_, u5_, u6_, u7_;
            uint32_t *d;

            u16 += du; u1_ = (uint32_t)u16 >> 16;
            u16 += du; u2_ = (uint32_t)u16 >> 16;
            u16 += du; u3_ = (uint32_t)u16 >> 16;
            u16 += du; u4_ = (uint32_t)u16 >> 16;
            u16 += du; u5_ = (uint32_t)u16 >> 16;
            u16 += du; u6_ = (uint32_t)u16 >> 16;
            u16 += du; u7_ = (uint32_t)u16 >> 16;
            u16 += du;
            d = MENU_DST8(crb, off, x);
            d[0] = pal[idx[vbase + u0_]];
            d[1] = pal[idx[vbase + u1_]];
            d[4] = pal[idx[vbase + u2_]];
            d[5] = pal[idx[vbase + u3_]];
            d[8] = pal[idx[vbase + u4_]];
            d[9] = pal[idx[vbase + u5_]];
            d[12] = pal[idx[vbase + u6_]];
            d[13] = pal[idx[vbase + u7_]];
            wrote += 8;
        }
        for (; x <= xr; x++) {
            *MENU_DST(x) = pal[idx[vbase + ((uint32_t)u16 >> 16)]];
            u16 += du;
            wrote++;
        }
    } else {
        for (x = xl; x <= xr; x++) {
            int uu = (int)(ur >> 36), vv = (int)(vr >> 36);

            uu = uu < 0 ? 0 : uu > (int)twm ? (int)twm : uu;
            vv = vv < 0 ? 0 : vv > (int)thm ? (int)thm : vv;
            *MENU_DST(x) = pal[idx[((uint32_t)vv << twlog) + (uint32_t)uu]];
            ur += ufx;
            vr += vfx;
            wrote++;
        }
    }
    return wrote;
}

#define MENU_BLEND_PIXEL(X, UU, VV) MENU_BLEND_TEXEL(X, idx[((uint32_t)(VV) << twlog) + (uint32_t)(UU)])

/* The first index in [0, n] whose u is past `t` in the span's direction (u falls when du < 0): the binary
   search that finds where a row's art begins and ends in a span without a 64-bit division (a call to a
   software routine on the PPU). i = n is the sentinel past the span's last pixel. u is 16.16 texels. */
static int menu_span_lower16(int32_t u, int32_t du, int n, int32_t t) {
    int a = 0, b = n;

    while (a < b) {
        int m = (a + b) >> 1;
        int32_t um = u + m * du;
        int past = du > 0 ? um >= t : um <= t;

        if (!past) a = m + 1; else b = m;
    }
    return a;
}

/* Narrows a span to the texels its row actually has: [lo, hi] are the row's first and last non-transparent
   texel and the rest would write nothing. u runs from u16 at xl, du a pixel. Returns 0 when the span misses the
   row's art. The bounds are in floor(u): a texel is in the art while lo <= floor(u) <= hi, i.e. lo << 16 <= u <
   (hi + 1) << 16. */
static int menu_span_trim(int32_t u16, int32_t du, int xl, int xr, int lo, int hi, int *pxl, int *pxr, int32_t *pu16) {
    int32_t ua = lo << 16, ub = (hi + 1) << 16; /* ua: the art's first u, ub: the first u past it */
    int n = xr - xl, i0, i1;

    if (du == 0) {
        int t = (int)((uint32_t)u16 >> 16);

        if (t < lo || t > hi) return 0;
        *pxl = xl;
        *pxr = xr;
        *pu16 = u16;
        return 1;
    }
    if (du > 0) {
        i0 = menu_span_lower16(u16, du, n + 1, ua); /* first u in the art */
        i1 = menu_span_lower16(u16, du, n + 1, ub) - 1; /* last u in it */
    } else {
        i0 = menu_span_lower16(u16, du, n + 1, ub - 1); /* first u before its end */
        i1 = menu_span_lower16(u16, du, n + 1, ua - 1) - 1; /* last u at or past its start */
    }
    if (i0 > n) return 0;
    if (i1 > n) i1 = n;
    if (i0 > i1) return 0;
    *pxl = xl + i0;
    *pxr = xl + i1;
    *pu16 = u16 + i0 * du;
    return 1;
}

/* One run of a menu span whose texels sit at consecutive bytes from vbase + u (no wrap inside the run). This is
   the same eight-pixel loop as the 1:1 path, pulled out so the repeating layers can use it in pieces: they step
   one texel a pixel but wrap at the texture edge, and the masked per-pixel address arithmetic is what made them
   five times slower than the 1:1 sprites. */
static __attribute__((noinline)) unsigned menu_span_linear(const uint8_t *idx, const uint32_t *bl,
                                                           uint32_t vbase, uint32_t u, int xl, int xr,
                                                           uint32_t crb, const uint16_t *off) {
    uint32_t ti = vbase + u;
    unsigned wrote = 0;
    int x;

    x = xl;
    for (; x <= xr && (x & 7) != 0; x++, ti++) { /* the eight-pixel loop needs x on a group boundary */
        MENU_BLEND_TEXEL(x, idx[ti]);
    }
    for (; x + 7 <= xr; x += 8, ti += 8) {
        MENU_BLEND8(MENU_DST8(crb, off, x), idx[ti], idx[ti + 1], idx[ti + 2], idx[ti + 3],
                    idx[ti + 4], idx[ti + 5], idx[ti + 6], idx[ti + 7]);
    }
    for (; x <= xr; x++, ti++) {
        MENU_BLEND_TEXEL(x, idx[ti]);
    }
    return wrote;
}

/* Temporary: the four most common u steps of each loop, weighted by the pixels they covered. */
static void msp_note_du(int path, int32_t du, unsigned n) {
    int i, min = 0;

    for (i = 0; i < 4; i++) {
        if (sMspDuPix[path][i] != 0 && sMspDu[path][i] == du) {
            sMspDuPix[path][i] += n;
            return;
        }
        if (sMspDuPix[path][i] < sMspDuPix[path][min]) {
            min = i;
        }
    }
    if (n > sMspDuPix[path][min]) {
        sMspDu[path][min] = du;
        sMspDuPix[path][min] = n;
    }
}

/* A menu span whose texture is drawn with TEX1's linear filter and whose v is fixed (the menus' horizontal
   bands): average the two texel rows a sample sits between, once a pixel. The Flash art stores a two-row colour
   dither for the PS2's 16-bit output; at 720p, with integer v, a true linear sample takes one row and the dither
   shows as bands. The half-texel vertical box is the filter the art was authored for, and cheaper than four taps. */
static __attribute__((noinline)) unsigned menu_span_box(const MenuSpan *ms, uint32_t crb, const uint16_t *off,
                                                        int xl, int xr, int uvfree, int64_t ur, int64_t vr) {
    const uint8_t *idx = ms->idx;
    const uint32_t *bl = ms->bl;
    uint32_t twlog = ms->twlog, twm = ms->twm, thm = ms->thm;
    int32_t u16 = (int32_t)(ur >> 20), du = (int32_t)((ms->ufx + (ms->ufx < 0 ? 0xFFFFF : 0)) >> 20);
    uint32_t v0, v1, b0, b1;
    int lo = 0, hi = (int)twm, x;
    unsigned wrote = 0;
    uint64_t mt0 = now_ns();
    uint32_t *bq = NULL;

    if (ms->repeat) {
        v0 = (uint32_t)(vr >> 36) & thm;
        v1 = (v0 + 1) & thm;
    } else {
        int vv;

        if (uvfree) {
            vv = (int)(vr >> 36);
        } else {
            vv = (int)(vr >> 36);
            vv = vv < 0 ? 0 : vv > (int)thm ? (int)thm : vv;
        }
        v0 = (uint32_t)vv;
        v1 = v0 + 1 > thm ? thm : v0 + 1;
    }
    b0 = v0 << twlog;
    b1 = v1 << twlog;
    if (ms->rowmin != NULL) { /* the two rows' art as one range */
        int lo0 = (int)ms->rowmin[v0], hi0 = (int)ms->rowmax[v0];
        int lo1 = (int)ms->rowmin[v1], hi1 = (int)ms->rowmax[v1];

        if (lo0 > hi0) { lo = lo1; hi = hi1; }
        else if (lo1 > hi1) { lo = lo0; hi = hi0; }
        else { lo = lo0 < lo1 ? lo0 : lo1; hi = hi0 > hi1 ? hi0 : hi1; }
    }
    if (lo > hi) {
        return 0;
    }
    if (lo > 0 || hi < (int)twm) {
        if (ms->repeat) {
            int64_t uend = ur + ms->ufx * (int64_t)(xr - xl);

            if (ur >= 0 && uend >= 0 && (ur >> 36) <= (int64_t)twm && (uend >> 36) <= (int64_t)twm &&
                !menu_span_trim(u16, du, xl, xr, lo, hi, &xl, &xr, &u16)) {
                return 0;
            }
        } else if (uvfree) {
            if (!menu_span_trim(u16, du, xl, xr, lo, hi, &xl, &xr, &u16)) {
                return 0;
            }
        }
    }
    if (ms->repeat) {
        x = xl;
        for (; x <= xr && (x & 7) != 0; x++) {
            uint32_t u = ((uint32_t)u16 >> 16) & twm;

            MENU_BLEND_BP(x, MENU_AVG2(bl[idx[b0 + u]], bl[idx[b1 + u]]));
            u16 += du;
        }
        for (; x + 7 <= xr; x += 8) {
            uint32_t u0_ = ((uint32_t)u16 >> 16) & twm, u1_, u2_, u3_, u4_, u5_, u6_, u7_;

            u16 += du; u1_ = ((uint32_t)u16 >> 16) & twm;
            u16 += du; u2_ = ((uint32_t)u16 >> 16) & twm;
            u16 += du; u3_ = ((uint32_t)u16 >> 16) & twm;
            u16 += du; u4_ = ((uint32_t)u16 >> 16) & twm;
            u16 += du; u5_ = ((uint32_t)u16 >> 16) & twm;
            u16 += du; u6_ = ((uint32_t)u16 >> 16) & twm;
            u16 += du; u7_ = ((uint32_t)u16 >> 16) & twm;
            u16 += du;
            MENU_BLEND8_AVG(MENU_DST8(crb, off, x), idx[b0 + u0_], idx[b0 + u1_], idx[b0 + u2_], idx[b0 + u3_],
                            idx[b0 + u4_], idx[b0 + u5_], idx[b0 + u6_], idx[b0 + u7_],
                            idx[b1 + u0_], idx[b1 + u1_], idx[b1 + u2_], idx[b1 + u3_],
                            idx[b1 + u4_], idx[b1 + u5_], idx[b1 + u6_], idx[b1 + u7_]);
        }
        for (; x <= xr; x++) {
            uint32_t u = ((uint32_t)u16 >> 16) & twm;

            MENU_BLEND_BP(x, MENU_AVG2(bl[idx[b0 + u]], bl[idx[b1 + u]]));
            u16 += du;
        }
    } else if (uvfree) {
        x = xl;
        for (; x <= xr && (x & 7) != 0; x++) {
            uint32_t u = (uint32_t)u16 >> 16;

            MENU_BLEND_BP(x, MENU_AVG2(bl[idx[b0 + u]], bl[idx[b1 + u]]));
            u16 += du;
        }
        for (; x + 7 <= xr; x += 8) {
            uint32_t u0_ = (uint32_t)u16 >> 16, u1_, u2_, u3_, u4_, u5_, u6_, u7_;

            u16 += du; u1_ = (uint32_t)u16 >> 16;
            u16 += du; u2_ = (uint32_t)u16 >> 16;
            u16 += du; u3_ = (uint32_t)u16 >> 16;
            u16 += du; u4_ = (uint32_t)u16 >> 16;
            u16 += du; u5_ = (uint32_t)u16 >> 16;
            u16 += du; u6_ = (uint32_t)u16 >> 16;
            u16 += du; u7_ = (uint32_t)u16 >> 16;
            u16 += du;
            MENU_BLEND8_AVG(MENU_DST8(crb, off, x), idx[b0 + u0_], idx[b0 + u1_], idx[b0 + u2_], idx[b0 + u3_],
                            idx[b0 + u4_], idx[b0 + u5_], idx[b0 + u6_], idx[b0 + u7_],
                            idx[b1 + u0_], idx[b1 + u1_], idx[b1 + u2_], idx[b1 + u3_],
                            idx[b1 + u4_], idx[b1 + u5_], idx[b1 + u6_], idx[b1 + u7_]);
        }
        for (; x <= xr; x++) {
            uint32_t u = (uint32_t)u16 >> 16;

            MENU_BLEND_BP(x, MENU_AVG2(bl[idx[b0 + u]], bl[idx[b1 + u]]));
            u16 += du;
        }
    } else {
        for (x = xl; x <= xr; x++) {
            int uu = (int)(u16 >> 16);

            uu = uu < 0 ? 0 : uu > (int)twm ? (int)twm : uu;
            MENU_BLEND_BP(x, MENU_AVG2(bl[idx[b0 + (uint32_t)uu]], bl[idx[b1 + (uint32_t)uu]]));
            u16 += du;
        }
    }
    sProfMspNs[4] += now_ns() - mt0;
    msp_note_du(4, du, (unsigned)(xr - xl + 1));
    return wrote;
}

/* A menu triangle's span with a palette that has transparent entries but no alpha above 0x80. Four loops: the
   texture repeats (mask), a 1:1 copy (u runs with x, v is fixed: the texture is walked linearly), the span's
   coordinates are all inside the texture (the menus' usual case: no clamp at all), and the general one. The clamp
   costs four branches a pixel, and this loop is where the menu's time goes. */
static __attribute__((noinline)) unsigned menu_span_blend_fast(const MenuSpan *ms, uint32_t crb, const uint16_t *off,
                                                               int xl, int xr, int uvfree,
                                                               int64_t ur, int64_t vr) {
    const uint8_t *idx = ms->idx;
    const uint32_t *bl = ms->bl;
    uint32_t twlog = ms->twlog, twm = ms->twm, thm = ms->thm;
    int64_t ufx = ms->ufx, vfx = ms->vfx;
    /* u is 16.16 texels here: a 32-bit add and shift a pixel instead of a 64-bit one. du rounds the step
       towards zero, so a span that starts inside the texture cannot leave it at its end. */
    int32_t u16 = (int32_t)(ur >> 20), du = (int32_t)((ufx + (ufx < 0 ? 0xFFFFF : 0)) >> 20);
    unsigned wrote = 0;
    int x;
    uint64_t mt0 = now_ns();

    if (ms->bilin && vfx == 0) {
        return menu_span_box(ms, crb, off, xl, xr, uvfree, ur, vr);
    }
    if (ms->repeat) {
        if (vfx == 0) {
            uint32_t vrow = ((uint32_t)(vr >> 36) & thm);
            uint32_t vbase = vrow << twlog;
            int u0 = (int)(u16 >> 16);
            int lo = (int)ms->rowmin[vrow], hi = (int)ms->rowmax[vrow];

            if (lo > hi) {
                return 0; /* every texel of the row is transparent */
            }
            if (lo > 0 || hi < (int)twm) { /* the row's art does not fill it: skip the empty margins */
                int64_t uend = ur + ufx * (int64_t)(xr - xl);

                if (ur >= 0 && uend >= 0 && (ur >> 36) <= (int64_t)twm && (uend >> 36) <= (int64_t)twm &&
                    !menu_span_trim(u16, du, xl, xr, lo, hi, &xl, &xr, &u16)) {
                    return 0;
                }
                u0 = (int)(u16 >> 16);
            }
            sMenuPathSpans[0]++;
            if (ufx == ((int64_t)1 << 36) && u0 >= 0 && u0 + (xr - xl) <= (int)twm) {
                /* A repeating texture mapped one texel per pixel, with the span inside one row: no mask needed
                   (the full-width background layers of the menus). */
                uint32_t ti = vbase + (uint32_t)u0;

                sMenuPathPix[1] += (unsigned)(xr - xl + 1);
                sMenuPathSpans[1]++;
                x = xl;
                for (; x <= xr && (x & 7) != 0; x++, ti++) { /* the eight-pixel loop needs x on a group boundary */
                    MENU_BLEND_TEXEL(x, idx[ti]);
                }
                for (; x + 7 <= xr; x += 8, ti += 8) {
                    MENU_BLEND8(MENU_DST8(crb, off, x), idx[ti], idx[ti + 1], idx[ti + 2], idx[ti + 3],
                        idx[ti + 4], idx[ti + 5], idx[ti + 6], idx[ti + 7]);
                }
                for (; x <= xr; x++, ti++) {
                    MENU_BLEND_TEXEL(x, idx[ti]);
                }
                sProfMspNs[1] += now_ns() - mt0;
                msp_note_du(1, du, (unsigned)(xr - xl + 1));
                return wrote;
            }
            if (ufx == ((int64_t)1 << 36)) {
                /* One texel a pixel, but the span crosses the texture edge (the scrolling cloud layers). Split it
                   at the wrap and walk each piece with the linear loop instead of masking every pixel. */
                uint32_t u = ((uint32_t)u16 >> 16) & twm;
                int x = xl;
                unsigned total = 0;

                while (x <= xr) {
                    uint32_t run = (twm + 1) - u;
                    int n = xr - x + 1;

                    if ((uint32_t)n < run) {
                        run = (uint32_t)n;
                    }
                    total += menu_span_linear(idx, bl, vbase, u, x, x + (int)run - 1, crb, off);
                    x += (int)run;
                    u = 0;
                }
                sMenuPathPix[1] += (unsigned)(xr - xl + 1);
                sMenuPathSpans[1]++;
                sProfMspNs[1] += now_ns() - mt0;
                msp_note_du(1, du, (unsigned)(xr - xl + 1));
                return wrote + total;
            }
            sMenuPathPix[0] += (unsigned)(xr - xl + 1);
            x = xl;
            for (; x <= xr && (x & 7) != 0; x++) { /* the eight-pixel loop needs x on a group boundary */
                MENU_BLEND_TEXEL(x, idx[vbase + (((uint32_t)u16 >> 16) & twm)]);
                u16 += du;
            }
            for (; x + 7 <= xr; x += 8) {
                uint32_t u0_ = ((uint32_t)u16 >> 16) & twm, u1_, u2_, u3_, u4_, u5_, u6_, u7_;

                u16 += du; u1_ = ((uint32_t)u16 >> 16) & twm;
                u16 += du; u2_ = ((uint32_t)u16 >> 16) & twm;
                u16 += du; u3_ = ((uint32_t)u16 >> 16) & twm;
                u16 += du; u4_ = ((uint32_t)u16 >> 16) & twm;
                u16 += du; u5_ = ((uint32_t)u16 >> 16) & twm;
                u16 += du; u6_ = ((uint32_t)u16 >> 16) & twm;
                u16 += du; u7_ = ((uint32_t)u16 >> 16) & twm;
                u16 += du;
                MENU_BLEND8(MENU_DST8(crb, off, x), idx[vbase + u0_], idx[vbase + u1_], idx[vbase + u2_], idx[vbase + u3_],
                            idx[vbase + u4_], idx[vbase + u5_], idx[vbase + u6_], idx[vbase + u7_]);
            }
            for (; x <= xr; x++) {
                MENU_BLEND_TEXEL(x, idx[vbase + (((uint32_t)u16 >> 16) & twm)]);
                u16 += du;
            }
        } else {
            for (x = xl; x <= xr; x++) {
                MENU_BLEND_PIXEL(x, (uint32_t)(ur >> 36) & twm, (uint32_t)(vr >> 36) & thm);
                ur += ufx;
                vr += vfx;
            }
        }
        sProfMspNs[0] += now_ns() - mt0;
        msp_note_du(0, du, (unsigned)(xr - xl + 1));
    } else if (uvfree && ufx == ((int64_t)1 << 36) && vfx == 0) {
        uint32_t vrow = (uint32_t)(vr >> 36);
        int lo = (int)ms->rowmin[vrow], hi = (int)ms->rowmax[vrow];
        int xl0 = xl, u0 = (int)(u16 >> 16);
        uint32_t ti;

        if (lo > hi) {
            return 0;
        }
        if (lo > 0 || hi < (int)twm) { /* (a 1:1 copy: the row's texels map straight to x) */
            int a = xl + (lo - u0), b = xl + (hi - u0);

            if (a > xl) xl = a;
            if (b < xr) xr = b;
            if (xl > xr) {
                return 0;
            }
        }
        ti = (vrow << twlog) + (uint32_t)(u0 + (xl - xl0));

        sMenuPathPix[1] += (unsigned)(xr - xl + 1);
        sMenuPathSpans[1]++;
        x = xl;
        for (; x <= xr && (x & 7) != 0; x++, ti++) {
            MENU_BLEND_TEXEL(x, idx[ti]);
        }
        for (; x + 7 <= xr; x += 8, ti += 8) {
            MENU_BLEND8(MENU_DST8(crb, off, x), idx[ti], idx[ti + 1], idx[ti + 2], idx[ti + 3],
                        idx[ti + 4], idx[ti + 5], idx[ti + 6], idx[ti + 7]);
        }
        for (; x <= xr; x++, ti++) {
            MENU_BLEND_TEXEL(x, idx[ti]);
        }
        sProfMspNs[1] += now_ns() - mt0;
        msp_note_du(1, du, (unsigned)(xr - xl + 1));
    } else if (uvfree && vfx == 0) {
        uint32_t vrow = (uint32_t)(vr >> 36);
        uint32_t vbase = vrow << twlog;
        int lo = (int)ms->rowmin[vrow], hi = (int)ms->rowmax[vrow];

        if (lo > hi) {
            return 0;
        }
        if (lo > 0 || hi < (int)twm) { /* skip the row's empty margins */
            if (!menu_span_trim(u16, du, xl, xr, lo, hi, &xl, &xr, &u16)) {
                return 0;
            }
        }
        sMenuPathPix[2] += (unsigned)(xr - xl + 1);
        sMenuPathSpans[2]++;
        x = xl;
        for (; x <= xr && (x & 7) != 0; x++) {
            MENU_BLEND_TEXEL(x, idx[vbase + ((uint32_t)u16 >> 16)]);
            u16 += du;
        }
        for (; x + 7 <= xr; x += 8) {
            uint32_t u0 = (uint32_t)u16 >> 16, u1, u2, u3, u4, u5, u6, u7;

            u16 += du; u1 = (uint32_t)u16 >> 16;
            u16 += du; u2 = (uint32_t)u16 >> 16;
            u16 += du; u3 = (uint32_t)u16 >> 16;
            u16 += du; u4 = (uint32_t)u16 >> 16;
            u16 += du; u5 = (uint32_t)u16 >> 16;
            u16 += du; u6 = (uint32_t)u16 >> 16;
            u16 += du; u7 = (uint32_t)u16 >> 16;
            u16 += du;
            MENU_BLEND8(MENU_DST8(crb, off, x), idx[vbase + u0], idx[vbase + u1], idx[vbase + u2], idx[vbase + u3],
                        idx[vbase + u4], idx[vbase + u5], idx[vbase + u6], idx[vbase + u7]);
        }
        for (; x <= xr; x++) {
            MENU_BLEND_TEXEL(x, idx[vbase + ((uint32_t)u16 >> 16)]);
            u16 += du;
        }
        sProfMspNs[2] += now_ns() - mt0;
        msp_note_du(2, du, (unsigned)(xr - xl + 1));
    } else if (uvfree) {
        sMenuPathPix[3] += (unsigned)(xr - xl + 1);
        sMenuPathSpans[3]++;
        for (x = xl; x + 3 <= xr; x += 4) {
            int64_t u0 = ur, v0 = vr, u1 = ur + ufx, v1 = vr + vfx;
            int64_t u2 = u1 + ufx, v2 = v1 + vfx, u3 = u2 + ufx, v3 = v2 + vfx;

            ur = u3 + ufx;
            vr = v3 + vfx;
            MENU_BLEND4(x, idx[((uint32_t)(v0 >> 36) << twlog) + (uint32_t)(u0 >> 36)],
                        idx[((uint32_t)(v1 >> 36) << twlog) + (uint32_t)(u1 >> 36)],
                        idx[((uint32_t)(v2 >> 36) << twlog) + (uint32_t)(u2 >> 36)],
                        idx[((uint32_t)(v3 >> 36) << twlog) + (uint32_t)(u3 >> 36)]);
        }
        for (; x <= xr; x++) {
            MENU_BLEND_PIXEL(x, (int)(ur >> 36), (int)(vr >> 36));
            ur += ufx;
            vr += vfx;
        }
        sProfMspNs[3] += now_ns() - mt0;
        msp_note_du(3, du, (unsigned)(xr - xl + 1));
    } else {
        sMenuPathPix[4] += (unsigned)(xr - xl + 1);
        sMenuPathSpans[4]++;
        for (x = xl; x <= xr; x++) {
            int uu = (int)(ur >> 36), vv = (int)(vr >> 36);

            uu = uu < 0 ? 0 : uu > (int)twm ? (int)twm : uu;
            vv = vv < 0 ? 0 : vv > (int)thm ? (int)thm : vv;
            MENU_BLEND_PIXEL(x, uu, vv);
            ur += ufx;
            vr += vfx;
        }
        sProfMspNs[4] += now_ns() - mt0;
        msp_note_du(4, du, (unsigned)(xr - xl + 1));
    }
    return wrote;
}

/* ---- The fast triangle path (PS3).
   The menus' triangles all share one state: a 32-bit frame buffer and depth buffer, depth always passing (so the
   depth is written without ever being read), the blend (Cs - Cd) * As + Cd, and one 8-bit paletted texture. In that
   state the general pixel() path does a vram_rw() per texture sample, palette entry, depth and colour pixel, each
   with the format's address arithmetic, and interpolates in double precision with three divisions a pixel.
   Here the whole state is hoisted out of the loop, positions are exact 1/16-pixel integers (the GS's own unit) so
   the edge functions are exact integer additions, depth / texture coordinates / colours are planes stepped by
   fixed-point additions, and the texture is the decoded linear one from fasttex_get(). Returns 0 when the state is
   not that one, and the caller falls back to the general path. */
static int draw_triangle_fast(Target *sf, int ctx, const Vertex *a, const Vertex *b, const Vertex *c) {
    uint64_t test = gs.test[ctx], zb = gs.zbuf[ctx], pr = gs.prim, t0 = gs.tex0[ctx], fr = gs.frame[ctx];
    uint64_t sc = gs.scissor[ctx], al = gs.alpha[ctx], cl = gs.clamp[ctx];
    const GsTest *td = &gs.testd[ctx];
    const GsZbuf *zd = &gs.zbufd[ctx];
    const GsPrim *pd = &gs.primd;
    const GsTex0 *t0d = &gs.tex0d[ctx];
    const GsFrame *fd = &gs.framed[ctx];
    const GsScissor *sd = &gs.scissord[ctx];
    const GsTex1 *t1d = &gs.tex1d[ctx];
    uint32_t fbp, fbw, zbp, tfx, tcc, tw, th, flatcol;
    FastTex *ft;
    int gouraud, wms, wmt, minu, maxu, minv, maxv, zwrite, passthrough;
    int64_t ax, ay, bx, by, cx, cy, area;
    int64_t e0dx, e0dy, e1dx, e1dy, e2dx, e2dy;
    int64_t zf = 0, zfx = 0, zfy = 0, uf = 0, ufx = 0, ufy = 0, vf = 0, vfx = 0, vfy = 0;
    int64_t rf = 0, rgf = 0, rbf = 0, raf = 0, rfx = 0, rgx = 0, rbx = 0, rax = 0, rfy = 0, rgy = 0, rby = 0, ray = 0;
    int x, y, xa, xb, ya, yb;

    if (fd->psm != 0 || fd->fbmsk != 0) {
        sFastMiss[0]++;
        return 0; /* a 32-bit frame buffer, nothing masked */
    }
    if (td->zte) {
        if (td->ztst != 1) {
            sFastMiss[1]++;
            return 0; /* depth test on and always passing */
        }
        if (zd->zpsm != 1) {
            sFastMiss[2]++;
            return 0; /* a 32-bit depth buffer */
        }
        zwrite = zd->zmsk == 0; /* ZBUF.ZMSK: depth tested but not written */
    } else {
        zwrite = 0; /* no depth test: no depth written either */
    }
    if (td->ate) {
        sFastMiss[3]++;
        return 0; /* no alpha test */
    }
    if (!pd->texture || !pd->fst) {
        sFastMiss[4]++;
        return 0; /* textured, integer texture coordinates */
    }
    if (!pd->abe || al != 0x44) {
        sFastMiss[5]++;
        return 0; /* blending (Cs - Cd) * As + Cd */
    }
    {
        uint64_t dt0 = now_ns();
        uint32_t prevSerial = (uint32_t)sDecodeSerial;

        ft = fasttex_get(ctx);
        sProfDecodeNs += now_ns() - dt0;
#if defined(PORT_PS3)
        if (ft != NULL && sTexDumpArmed && (int)sFrame == (int)sTexDumpFrame) {
            fprintf(stderr, "  PRIMTEX prim=%u tex=%u dec=%d\n", sCurPrim, ft->serial,
                    (int)((uint32_t)sDecodeSerial != prevSerial));
            fflush(stderr);
        }
#endif
    }
    if (ft == NULL) {
        sFastMiss[6]++;
        return 0;
    }
    if (sFastTri == 0) {
        sTriTest = test;
        sTriAlpha = al;
        sTriZbuf = zb;
        sTriFrame = fr;
        sTriPrim = pr;
        sTriTex0 = t0;
        sTriClamp = cl;
    }
    fbp = fd->fbp << 5;
    fbw = fd->fbw;
    zbp = zd->zbp << 5;
    gouraud = pd->gouraud;
    tfx = t0d->tfx;
    tcc = t0d->tcc;
    passthrough = (tfx == 1 && tcc == 1);
    tw = ft->tw;
    th = ft->th;
    wms = (int)(cl & 3);
    wmt = (int)((cl >> 2) & 3);
    minu = (int)((cl >> 4) & 0x3FF);
    maxu = (int)((cl >> 14) & 0x3FF);
    minv = (int)((cl >> 24) & 0x3FF);
    maxv = (int)((cl >> 34) & 0x3FF);
    flatcol = vcol(c);

    ax = (int64_t)(a->x * 16.0f); ay = (int64_t)(a->y * 16.0f);
    bx = (int64_t)(b->x * 16.0f); by = (int64_t)(b->y * 16.0f);
    cx = (int64_t)(c->x * 16.0f); cy = (int64_t)(c->y * 16.0f);
    area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
    if (area == 0) {
        return 1;
    }
    if (area < 0) { /* the winding does not matter to the GS: make the edge tests all ">=" */
        const Vertex *t = b;
        int64_t tt;
        b = c;
        c = t;
        tt = bx; bx = cx; cx = tt;
        tt = by; by = cy; cy = tt;
        area = -area;
    }
    {
        float fminx = a->x, fmaxx = a->x, fminy = a->y, fmaxy = a->y;
        int sx0, sx1, sy0, sy1;

        if (b->x < fminx) fminx = b->x;
        if (c->x < fminx) fminx = c->x;
        if (b->x > fmaxx) fmaxx = b->x;
        if (c->x > fmaxx) fmaxx = c->x;
        if (b->y < fminy) fminy = b->y;
        if (c->y < fminy) fminy = c->y;
        if (b->y > fmaxy) fmaxy = b->y;
        if (c->y > fmaxy) fmaxy = c->y;
        xa = (int)fminx; xb = (int)fmaxx; ya = (int)fminy; yb = (int)fmaxy;
        sx0 = sd->x0; sx1 = sd->x1;
        sy0 = sd->y0; sy1 = sd->y1;
        if (xa < sx0) xa = sx0;
        if (xb > sx1) xb = sx1;
        if (ya < sy0) ya = sy0;
        if (yb > sy1) yb = sy1;
        if (xa < 0) xa = 0;
        if (xb > SURF_W - 1) xb = SURF_W - 1;
        if (ya < 0) ya = 0;
        if (yb > SURF_H - 1) yb = SURF_H - 1;
        if (xa > xb || ya > yb) {
            return 1;
        }
    }
    /* The edge functions are in 1/16-pixel units (X = x << 4), so one screen pixel is 16 units: the steps the
       inner loops add are the derivatives at that scale. (They used to be the per-unit ones, which made every
       triangle sample a sixteenth of its texture range: the menus' pictures came out as huge blocks.) */
    e0dx = -(cy - by) << 4; e0dy = (cx - bx) << 4;
    e1dx = -(ay - cy) << 4; e1dy = (ax - cx) << 4;
    e2dx = -(by - ay) << 4; e2dy = (bx - ax) << 4;
    {
        int64_t X = (int64_t)xa << 4, Y = (int64_t)ya << 4;
        int64_t e0 = (cx - bx) * (Y - by) - (cy - by) * (X - bx);
        int64_t e1 = (ax - cx) * (Y - cy) - (ay - cy) * (X - cx);
        int64_t e2 = (bx - ax) * (Y - ay) - (by - ay) * (X - ax);
        double inv = 1.0 / (double)area;

        zf = (int64_t)(((double)a->z * (double)e0 + (double)b->z * (double)e1 + (double)c->z * (double)e2) * inv * 4294967296.0);
        zfx = (int64_t)(((double)a->z * (double)e0dx + (double)b->z * (double)e1dx + (double)c->z * (double)e2dx) * inv * 4294967296.0);
        zfy = (int64_t)(((double)a->z * (double)e0dy + (double)b->z * (double)e1dy + (double)c->z * (double)e2dy) * inv * 4294967296.0);
        uf = (int64_t)(((double)a->u * (double)e0 + (double)b->u * (double)e1 + (double)c->u * (double)e2) * inv * 4294967296.0);
        ufx = (int64_t)(((double)a->u * (double)e0dx + (double)b->u * (double)e1dx + (double)c->u * (double)e2dx) * inv * 4294967296.0);
        ufy = (int64_t)(((double)a->u * (double)e0dy + (double)b->u * (double)e1dy + (double)c->u * (double)e2dy) * inv * 4294967296.0);
        vf = (int64_t)(((double)a->v * (double)e0 + (double)b->v * (double)e1 + (double)c->v * (double)e2) * inv * 4294967296.0);
        vfx = (int64_t)(((double)a->v * (double)e0dx + (double)b->v * (double)e1dx + (double)c->v * (double)e2dx) * inv * 4294967296.0);
        vfy = (int64_t)(((double)a->v * (double)e0dy + (double)b->v * (double)e1dy + (double)c->v * (double)e2dy) * inv * 4294967296.0);
        if (gouraud) {
            rf = (int64_t)(((double)a->r * (double)e0 + (double)b->r * (double)e1 + (double)c->r * (double)e2) * inv * 4294967296.0);
            rgf = (int64_t)(((double)a->g * (double)e0 + (double)b->g * (double)e1 + (double)c->g * (double)e2) * inv * 4294967296.0);
            rbf = (int64_t)(((double)a->b * (double)e0 + (double)b->b * (double)e1 + (double)c->b * (double)e2) * inv * 4294967296.0);
            raf = (int64_t)(((double)a->a * (double)e0 + (double)b->a * (double)e1 + (double)c->a * (double)e2) * inv * 4294967296.0);
            rfx = (int64_t)(((double)a->r * (double)e0dx + (double)b->r * (double)e1dx + (double)c->r * (double)e2dx) * inv * 4294967296.0);
            rgx = (int64_t)(((double)a->g * (double)e0dx + (double)b->g * (double)e1dx + (double)c->g * (double)e2dx) * inv * 4294967296.0);
            rbx = (int64_t)(((double)a->b * (double)e0dx + (double)b->b * (double)e1dx + (double)c->b * (double)e2dx) * inv * 4294967296.0);
            rax = (int64_t)(((double)a->a * (double)e0dx + (double)b->a * (double)e1dx + (double)c->a * (double)e2dx) * inv * 4294967296.0);
            rfy = (int64_t)(((double)a->r * (double)e0dy + (double)b->r * (double)e1dy + (double)c->r * (double)e2dy) * inv * 4294967296.0);
            rgy = (int64_t)(((double)a->g * (double)e0dy + (double)b->g * (double)e1dy + (double)c->g * (double)e2dy) * inv * 4294967296.0);
            rby = (int64_t)(((double)a->b * (double)e0dy + (double)b->b * (double)e1dy + (double)c->b * (double)e2dy) * inv * 4294967296.0);
            ray = (int64_t)(((double)a->a * (double)e0dy + (double)b->a * (double)e1dy + (double)c->a * (double)e2dy) * inv * 4294967296.0);
        }
    }
    {
        unsigned wrote = 0, tested = 0;
        int64_t zr, ur, vr, rr, rg2, rb2, ra2;
        /* The menus' triangles: depth always passes and is written, flat shading, and the source colour is the
           texel itself (TEX0's TFX = 1 with TCC = 1, or TFX = 0 modulated by the GS's default white: 0x80 a
           channel, and (c * 0x80) >> 7 = c). A non-white flat colour is folded into a per-triangle blend table
           below. Only the texture coordinates are interpolated. */
        int menu_ok = zwrite && !gouraud && wms <= 1 && wmt <= 1 && tcc && !ft->alpha_hi &&
                      (passthrough || tfx == 0);
        int menu_white = menu_ok && (passthrough || flatcol == 0x80808080u);
        int repeat = (wms == 0 && wmt == 0);
        int twm = (int)tw - 1, thm = (int)th - 1;
        uint32_t twlog = ft->twlog;
        uint32_t mbl[256];
        MenuSpan mspan;
        TriEdge se0, se1, se2;

        if (menu_ok && !menu_white) {
            menu_mod_table(mbl, ft->pal, flatcol);
        }
        if (menu_ok && ft->alpha_none) {
            return 1; /* every texel is transparent: the spans would write nothing */
        }
        mspan.idx = ft->idx;
        mspan.pal = ft->pal;
        mspan.bl = menu_white ? ft->bl : mbl;
        mspan.rowmin = ft->rowmin;
        mspan.rowmax = ft->rowmax;
        mspan.twlog = twlog;
        mspan.twm = (uint32_t)twm;
        mspan.thm = (uint32_t)thm;
        mspan.repeat = repeat;
        mspan.ufx = ufx;
        mspan.vfx = vfx;
        mspan.bilin = t1d->mmag || (t1d->mmin & 1);
        if (menu_ok) {
            sMenuTri++;
        } else if (zwrite && !gouraud && wms <= 1 && wmt <= 1) {
            sMenuNear++; /* everything but the texture state matches: what keeps it out? */
            sMenuNearCol = flatcol;
        }

        tri_edge_init(&se0, bx, by, cx, cy, ((int64_t)ya - 1) << 4);
        tri_edge_init(&se1, cx, cy, ax, ay, ((int64_t)ya - 1) << 4);
        tri_edge_init(&se2, ax, ay, bx, by, ((int64_t)ya - 1) << 4);
        {
        uint64_t sp0 = now_ns();
        for (y = ya; y <= yb; y++) {
            uint32_t crb = (fbp + ((uint32_t)y & ~0x1Fu) * fbw) << 6;
            uint32_t zrb = (zbp + ((uint32_t)y & ~0x1Fu) * fbw) << 6;
            const uint16_t *off = sOff32[y & 31], *offz = sOff32Z[y & 31];
            int xl, xr, step;

            if (tri_span(&se0, &se1, &se2, xa, xb, &xl, &xr)) {
                step = xl - xa;
                zr = zf + zfx * step;
                ur = uf + ufx * step;
                vr = vf + vfx * step;
                rr = rf + rfx * step;
                rg2 = rgf + rgx * step;
                rb2 = rbf + rbx * step;
                ra2 = raf + rax * step;
                tested += (unsigned)(xr - xl + 1);
                if (menu_ok) {
                    int uvfree;

                    sMenuPix += (unsigned)(xr - xl + 1);

                    {
                        int64_t ur1 = ur + ufx * (int64_t)(xr - xl), vr1 = vr + vfx * (int64_t)(xr - xl);

                        uvfree = repeat ||
                                 ((ur >> 36) >= 0 && (ur >> 36) <= twm && (ur1 >> 36) >= 0 && (ur1 >> 36) <= twm &&
                                  (vr >> 36) >= 0 && (vr >> 36) <= thm && (vr1 >> 36) >= 0 && (vr1 >> 36) <= thm);
                    }
                    if (menu_white && ft->opaque) { /* every entry's alpha is 0x80: the blend is a plain copy */
                        wrote += menu_span_opaque(&mspan, crb, off, xl, xr, uvfree, ur, vr);
                    } else {
                        wrote += menu_span_blend_fast(&mspan, crb, off, xl, xr, uvfree, ur, vr);
                    }
                } else {
                    for (x = xl; x <= xr; x++) {
                        uint32_t page = ((uint32_t)x >> 6) << 11;
                        uint32_t *cw = &sVram[(crb + page + off[x & 63]) & 0xFFFFF];
                        int uu = (int)(ur >> 36), vv = (int)(vr >> 36);
                        uint32_t tc, col, sr, sg, sb, sa;

                        if (wms == 1) {
                            uu = uu < 0 ? 0 : uu >= (int)tw ? (int)tw - 1 : uu;
                        } else if (wms == 0) {
                            uu &= (int)tw - 1;
                        } else if (wms == 2) {
                            uu = uu < minu ? minu : uu > maxu ? maxu : uu;
                        } else {
                            uu = (uu & minu) | maxu;
                        }
                        if (wmt == 1) {
                            vv = vv < 0 ? 0 : vv >= (int)th ? (int)th - 1 : vv;
                        } else if (wmt == 0) {
                            vv &= (int)th - 1;
                        } else if (wmt == 2) {
                            vv = vv < minv ? minv : vv > maxv ? maxv : vv;
                        } else {
                            vv = (vv & minv) | maxv;
                        }
                        if (uu < 0) uu = 0; else if (uu >= (int)tw) uu = (int)tw - 1;
                        if (vv < 0) vv = 0; else if (vv >= (int)th) vv = (int)th - 1;
                        tc = ft->pal[ft->idx[((uint32_t)vv << twlog) + (uint32_t)uu]];
                        if (mspan.bilin && vfx == 0) {
                            /* TEX1's linear filter over the Flash art's two-row dither: average the next row
                               in, as the fast span loops do. (These triangles miss the fast path, usually for
                               a palette entry above alpha 1.0, but their art still needs the filter.) */
                            int vv1 = wmt == 0 ? (vv + 1) & ((int)th - 1) : (vv + 1 < (int)th ? vv + 1 : vv);

                            tc = MENU_AVG2(tc, ft->pal[ft->idx[((uint32_t)vv1 << twlog) + (uint32_t)uu]]);
                        }
                        if (gouraud) {
                            col = (uint32_t)(rr >> 32) | (uint32_t)(rg2 >> 32) << 8 | (uint32_t)(rb2 >> 32) << 16 |
                                  (uint32_t)(ra2 >> 32) << 24;
                        } else {
                            col = flatcol;
                        }
                        {
                            uint32_t cr = col & 0xFF, cg = (col >> 8) & 0xFF, cb = (col >> 16) & 0xFF, ca = col >> 24;
                            uint32_t tr = tc & 0xFF, tg = (tc >> 8) & 0xFF, tb = (tc >> 16) & 0xFF, ta = tc >> 24;

                            if (tfx == 0) {
                                sr = (tr * cr) >> 7;
                                sg = (tg * cg) >> 7;
                                sb = (tb * cb) >> 7;
                                sa = tcc ? (ta * ca) >> 7 : ca;
                            } else if (tfx == 1) {
                                sr = tr; sg = tg; sb = tb;
                                sa = tcc ? ta : ca;
                            } else {
                                sr = ((tr * cr) >> 7) + ca;
                                sg = ((tg * cg) >> 7) + ca;
                                sb = ((tb * cb) >> 7) + ca;
                                sa = tcc ? ta + ca : ca;
                            }
                            if (sr > 255) sr = 255;
                            if (sg > 255) sg = 255;
                            if (sb > 255) sb = 255;
                            if (sa > 255) sa = 255;
                        }
                        if (sa == 128) { /* (Cs - Cd) * 0x80 >> 7 + Cd = Cs */
                            *cw = sr | sg << 8 | sb << 16 | sa << 24;
                        } else {
                            uint32_t d = *cw;
                            int dr = (int)(d & 0xFF), dg = (int)((d >> 8) & 0xFF), db = (int)((d >> 16) & 0xFF);
                            int nr = (((int)sr - dr) * (int)sa >> 7) + dr;
                            int ng = (((int)sg - dg) * (int)sa >> 7) + dg;
                            int nb = (((int)sb - db) * (int)sa >> 7) + db;
                            *cw = (uint32_t)(nr < 0 ? 0 : nr > 255 ? 255 : nr) |
                                  (uint32_t)(ng < 0 ? 0 : ng > 255 ? 255 : ng) << 8 |
                                  (uint32_t)(nb < 0 ? 0 : nb > 255 ? 255 : nb) << 16 | sa << 24;
                        }
                        if (zwrite) {
                            uint32_t *zw = &sVram[(zrb + page + offz[x & 63]) & 0xFFFFF];
                            *zw = zr <= 0 ? 0 : (uint32_t)(zr >> 32);
                        }
                        wrote++;
                        zr += zfx; ur += ufx; vr += vfx;
                        rr += rfx; rg2 += rgx; rb2 += rbx; ra2 += rax;
                    }
                }
            }
            zf += zfy; uf += ufy; vf += vfy;
            rf += rfy; rgf += rgy; rbf += rby; raf += ray;
        }
        sProfSpanNs += now_ns() - sp0;
        }
        sf->drawn += wrote;
        sPix[3] += wrote;
        sTriPassed += wrote;
        sTriTested += tested;
    }
    return 1;
}

static float edge(const Vertex *a, const Vertex *b, float x, float y) {
    return (b->x - a->x) * (y - a->y) - (b->y - a->y) * (x - a->x);
}

static void draw_triangle(Target *sf, int ctx, const Vertex *a, const Vertex *b, const Vertex *c) {
    float area = edge(a, b, c->x, c->y);
    int gouraud = (gs.prim >> 3) & 1;
    float minx = a->x, maxx = a->x, miny = a->y, maxy = a->y;
    int x, y;
#if defined(PORT_PS3)
    uint64_t rt0 = now_ns();

    if (draw_triangle_fast(sf, ctx, a, b, c)) {
        uint64_t dt = now_ns() - rt0;
        sFastTri++;
        sProfRasterNs += dt;
        sProfTriNs += dt;
        return;
    }
    if (sSlowTri == 0) {
        sSlowTest = gs.test[ctx];
        sSlowAlpha = gs.alpha[ctx];
        sSlowZbuf = gs.zbuf[ctx];
        sSlowFrame = gs.frame[ctx];
        sSlowPrim = gs.prim;
        sSlowTex0 = gs.tex0[ctx];
        sSlowClamp = gs.clamp[ctx];
    }
    sSlowTri++;
#endif

    if (area == 0.0f) {
        return;
    }
#if defined(PORT_PS3)
    sProfPrims++;
    if (sf >= sTargets && sf < sTargets + 16) sProfTarget[sf - sTargets]++;
    rt0 = now_ns();
#endif
    if (b->x < minx) { minx = b->x; } if (c->x < minx) { minx = c->x; }
    if (b->x > maxx) { maxx = b->x; } if (c->x > maxx) { maxx = c->x; }
    if (b->y < miny) { miny = b->y; } if (c->y < miny) { miny = c->y; }
    if (b->y > maxy) { maxy = b->y; } if (c->y > maxy) { maxy = c->y; }
    if (minx < 0) { minx = 0; } if (miny < 0) { miny = 0; }
    if (maxx > SURF_W - 1) { maxx = SURF_W - 1; } if (maxy > SURF_H - 1) { maxy = SURF_H - 1; }
    sTriTested += (unsigned)((int)maxx - (int)minx + 1) * (unsigned)((int)maxy - (int)miny + 1);
    for (y = (int)miny; y <= (int)maxy; y++) {
        for (x = (int)minx; x <= (int)maxx; x++) {
            /* weights in double precision and results rounded, not truncated: with float weights that sum to just
               under 1 a flat triangle's depth came out one unit low on some pixels, and the fighters' black outline
               hull (drawn at almost the same depth as the body) showed through as speckles */
            double w0 = (double)edge(b, c, (float)x, (float)y) / (double)area, w1 = (double)edge(c, a, (float)x, (float)y) / (double)area, w2 = 1.0 - w0 - w1;
            uint32_t col;

            if (w0 < 0.0 || w1 < 0.0 || w2 < -1e-9) {
                continue;
            }
            sTriPassed++;
            if (gouraud) {
                col = (uint32_t)(a->r * w0 + b->r * w1 + c->r * w2 + 0.5) | (uint32_t)(a->g * w0 + b->g * w1 + c->g * w2 + 0.5) << 8 |
                      (uint32_t)(a->b * w0 + b->b * w1 + c->b * w2 + 0.5) << 16 | (uint32_t)(a->a * w0 + b->a * w1 + c->a * w2 + 0.5) << 24;
            } else {
                col = vcol(c);
            }
            pixel(sf, ctx, x, y, (uint32_t)((double)a->z * w0 + (double)b->z * w1 + (double)c->z * w2 + 0.5),
                  shade(ctx, col, (float)(a->s * w0 + b->s * w1 + c->s * w2), (float)(a->t * w0 + b->t * w1 + c->t * w2),
                        (float)(a->q * w0 + b->q * w1 + c->q * w2), (int)(a->u * w0 + b->u * w1 + c->u * w2),
                        (int)(a->v * w0 + b->v * w1 + c->v * w2)));
        }
    }
#if defined(PORT_PS3)
    sProfRasterNs += now_ns() - rt0;
#endif
}

static void draw_line(Target *sf, int ctx, const Vertex *a, const Vertex *b) {
    float dx = b->x - a->x, dy = b->y - a->y;
    int n = (int)((dx < 0 ? -dx : dx) > (dy < 0 ? -dy : dy) ? (dx < 0 ? -dx : dx) : (dy < 0 ? -dy : dy)), i;

    for (i = 0; i <= n; i++) {
        float f = n ? (float)i / (float)n : 0.0f;
        pixel(sf, ctx, (int)(a->x + dx * f), (int)(a->y + dy * f), b->z, vcol(b));
    }
}

/* The seam's exact positions. A model's seam (the strip joining two of its parts: the back of Videl's shirt) is
   projected on the CPU and sent as plain GS triangles, rounded to the GS's 1/16 pixel (src/port/vu0_a.c, the seam
   routine); the parts beside it come out of the vertex programs, which the port draws at full precision. Their
   shared edges did not meet: pixels covered by neither showed the black outline behind, a dashed line down the
   seam, at 1x already and more at higher resolutions. The routine leaves here each vertex's position before the
   rounding, under the rounded one; a GS vertex with that rounded position (and depth) is drawn at it. Kept, not
   cleared (the game's thread writes while the render thread reads): an entry from before is off by less than the
   1/16 pixel the rounding was, and a read is checked against its key. BT3_SEAM_ROUND=1: as before. */
#define SEAM_SLOTS 16384
static struct { volatile uint64_t key; volatile float fx, fy; } sSeam[SEAM_SLOTS];
static int sSeamOn = -1;
static int sSeamWiden = 1; /* BT3_SEAM_WIDEN=0: seam triangles at their own size */

static uint64_t seam_key(uint32_t x, uint32_t y, uint32_t z) {
    return ((uint64_t)(z & 0xFFFFFF) << 32 | (uint64_t)(y & 0xFFFF) << 16 | (x & 0xFFFF)) | 1ull << 63; /* (never 0) */
}

#if defined(PORT_PS3)
/* With the drawing's thread: the positions of the step being computed, for the list that is handed over at its end.
   In the table at once they would take the place of some that the list being drawn still asks for. */
static struct { uint64_t key; float fx, fy; } sSeamNew[4096];
static unsigned sSeamNews;
static int sSeamHold;
#endif

void Port_SeamExact(uint32_t x, uint32_t y, uint32_t z, uint32_t fxBits, uint32_t fyBits) {
    uint64_t key = seam_key(x, y, z >> 4); /* (the seam goes to the GS as XYZF2: its depth is the word's bits 4..27) */
    float fx, fy;
    memcpy(&fx, &fxBits, 4);
    memcpy(&fy, &fyBits, 4);
    unsigned slot = (unsigned)((key * 0x9E3779B97F4A7C15ull) >> 50) & (SEAM_SLOTS - 1);
    if (sSeamOn < 0) {
        sSeamOn = getenv("BT3_SEAM_ROUND") == NULL || atoi(getenv("BT3_SEAM_ROUND")) == 0;
        sSeamWiden = getenv("BT3_SEAM_WIDEN") == NULL || atoi(getenv("BT3_SEAM_WIDEN")) != 0;
    }
#if defined(PORT_PS3)
    if (sSeamHold && sSeamNews < sizeof(sSeamNew) / sizeof(sSeamNew[0])) {
        sSeamNew[sSeamNews].key = key;
        sSeamNew[sSeamNews].fx = fx;
        sSeamNew[sSeamNews++].fy = fy;
        return;
    }
#endif
    __atomic_store_n(&sSeam[slot].key, 0, __ATOMIC_RELEASE); /* (a reader in between finds no key) */
    sSeam[slot].fx = fx;
    sSeam[slot].fy = fy;
    __atomic_store_n(&sSeam[slot].key, key, __ATOMIC_RELEASE);
}

#if defined(PORT_PS3)
static void seam_give(void) { /* (while nothing is being drawn) */
    unsigned i;

    for (i = 0; i < sSeamNews; i++) {
        unsigned slot = (unsigned)((sSeamNew[i].key * 0x9E3779B97F4A7C15ull) >> 50) & (SEAM_SLOTS - 1);
        sSeam[slot].key = sSeamNew[i].key;
        sSeam[slot].fx = sSeamNew[i].fx;
        sSeam[slot].fy = sSeamNew[i].fy;
    }
    sSeamNews = 0;
}
#endif

static int seam_exact(uint32_t x, uint32_t y, uint32_t z, float *fx, float *fy) {
    uint64_t key = seam_key(x, y, z);
    unsigned slot = (unsigned)((key * 0x9E3779B97F4A7C15ull) >> 50) & (SEAM_SLOTS - 1);
    if (sSeamOn != 1 || __atomic_load_n(&sSeam[slot].key, __ATOMIC_ACQUIRE) != key) {
        return 0;
    }
    *fx = sSeam[slot].fx;
    *fy = sSeam[slot].fy;
    return __atomic_load_n(&sSeam[slot].key, __ATOMIC_ACQUIRE) == key;
}

/* Which of gs.vtx are a seam's (seam_exact found them): a triangle of three is drawn a little larger (seam_widen). */
static uint8_t sVtxSeam[3];

/* A seam triangle, half a picture pixel larger all round (each corner moved that far from the middle, at the internal
   resolution). Even at their exact positions the seam and the parts beside it left a pixel open here and there,
   where one's edge has a corner the other's has not; overlapping them a little closes those. */
static void seam_widen(Vertex *t) {
    extern int gsScale;
    float cx = (t[0].x + t[1].x + t[2].x) / 3.0f, cy = (t[0].y + t[1].y + t[2].y) / 3.0f;
    float d = 0.5f / (float)(gsScale > 0 ? gsScale : 1);
    int i;
    for (i = 0; i < 3; i++) {
        float dx = t[i].x - cx, dy = t[i].y - cy, len = sqrtf(dx * dx + dy * dy);
        if (len > 1e-4f) {
            t[i].x += dx / len * d;
            t[i].y += dy / len * d;
        }
    }
}

#if defined(PORT_PS3)
/* Widescreen 2D layout (the PC's "Widescreen (beta)" menus, and a fight's HUD): the game draws its 2D for a 4:3
   picture, and the picture is shown at the display's shape. The PC renderer narrows each 2D piece to the 4:3
   picture's true shape and anchors it (port/src/gs/gs_draw.c, GsGpu_Draw); this build draws through the software
   rasteriser, so the same markers and the same rule are applied here, to the vertices before they are drawn. */
extern int Port_IsWide(void);
extern int Port_MenusWide(void);
extern int Port_PageAspectMilli(void);
extern int Port_AspectMilli(void);
extern int gPortMenuMode; /* ps3compat.c: the menus are running (Progress_Main) */
static int sMenuMode;     /* the same, as the game was when it handed the list over */
extern int gGsMainFbp;    /* gs_sony.c: the frame buffer the game shows */

static int sMenuAnchor;   /* gsAnchor: 0 none, 1..8 a HUD/2D part, 9..21 a widescreen menu part */
static int sMenuEdgeTop;  /* the page-edge part's rule (0x30 / 0x31) */
static int sMenuFillWide; /* pieces as wide as the 4:3 screen fill too (0x32) */
static float sMenuNudge, sMenuNudgeY;
static int sMenuFreeNow;  /* a piece that must not be cut at the 4:3 page's edge (0x2D / 0x2E) */

static void menu_marker(int effect) {
    if (effect == 0x70 && sGpu && !GS_NO_PICTURE) { /* the fight's HUD: the RSX draws it at the screen's size */
        extern void GsGpu_HudBegins(void); /* port/ps3/gs_rsx3d.c */
        GsGpu_HudBegins();
        return;
    }
    if (effect >= 0x22 && effect <= 0x2C) { /* centre / fill / left / right; centre, left, right, bars too; page; top; edge */
        sMenuAnchor = effect - 0x22 + 9;
        sMenuEdgeTop = 0;
        sMenuFillWide = 0;
        sMenuNudge = 0.0f;
        sMenuNudgeY = 0.0f;
        return;
    }
    if (effect >= 0x15 && effect <= 0x18) { /* 5/6: extended life bar; 7: loading page; 8: an announcement */
        sMenuAnchor = effect - 0x10;
        return;
    }
    if (effect >= 0x10 && effect <= 0x14) {
        sMenuAnchor = effect == 0x13 ? 0 : effect == 0x14 ? 4 : effect - 0x0F;
        return;
    }
    if (effect == 0x2F) { sMenuAnchor = 21; return; } /* a split page */
    if (effect == 0x34) { sMenuAnchor = 14; sMenuNudge = 0.0f; sMenuNudgeY = -24.0f; return; } /* LEFT_ALL moved up */
    if (effect == 0x33) { sMenuAnchor = 13; sMenuNudge = 18.0f; sMenuNudgeY = 0.0f; return; } /* CENTER_ALL moved right */
    if (effect == 0x32) { sMenuFillWide = 1; return; }
    if (effect == 0x30 || effect == 0x31) { sMenuAnchor = 18; sMenuEdgeTop = effect == 0x30 ? 1 : 2; return; }
    if (effect == 0x2D || effect == 0x2E) { sMenuFreeNow = effect == 0x2D; return; }
}

/* Whether a 2D piece is moving (sliding in or out), so that it is not cut at the 4:3 screen's edges: it then
   comes in from the edge of the wide picture. The same rule as the PC renderer (gs_draw.c, menu_piece_moving). */
#define MENU_MOVE_SLOTS 1024
typedef struct { uint64_t key; float x0, x1; unsigned seen, moved; int count; } MenuMove;
static MenuMove sMenuMove[MENU_MOVE_SLOTS];
static int menu_piece_moving(const Vertex *v, const Vertex *last, float x0, float x1, float h) {
    static int off = -1;
    uint64_t key = 1469598103934665603ull;
    float st[4];
    const unsigned char *b = (const unsigned char *)st;
    unsigned i, slot;
    MenuMove *m;

    if (off < 0) {
        off = getenv("BT3_MENU_MOVECLIP") != NULL; /* (testing: cut moving pieces too, as before) */
    }
    if (off) {
        return 0;
    }
    st[0] = v->s;
    st[1] = v->t;
    st[2] = last->s;
    st[3] = last->t;
    for (i = 0; i < sizeof(st); i++) {
        key = (key ^ b[i]) * 1099511628211ull;
    }
    slot = (unsigned)(key ^ (key >> 32)) & (MENU_MOVE_SLOTS - 1);
    for (i = 0; i < 8; i++, slot = (slot + 1) & (MENU_MOVE_SLOTS - 1)) {
        m = &sMenuMove[slot];
        if (m->key == key || m->key == 0 || gGsFrame - m->seen > 30) {
            break;
        }
    }
    if (i == 8) {
        return 0;
    }
    if (m->key != key || gGsFrame - m->seen > 30) {
        m->key = key; m->x0 = x0; m->x1 = x1; m->seen = gGsFrame; m->moved = 0; m->count = 1;
        return 0;
    }
    if (m->seen == gGsFrame) { /* a second one alike in this frame: alike pieces are taken as still */
        m->count++;
        return 0;
    }
    if (m->count > 1) {
        m->count = 1;
        m->x0 = x0;
        m->x1 = x1;
        m->seen = gGsFrame;
        return 0;
    }
    if ((x0 - m->x0 > 0.25f || m->x0 - x0 > 0.25f || x1 - m->x1 > 0.25f || m->x1 - x1 > 0.25f) &&
        x0 - m->x0 < 128.0f && m->x0 - x0 < 128.0f) {
        m->moved = gGsFrame;
    }
    m->x0 = x0;
    m->x1 = x1;
    m->seen = gGsFrame;
    return m->moved != 0 && gGsFrame - m->moved <= 1;
}

/* The picture's 2D pieces at the true shape of the 4:3 art, anchored where the screen's design has them; the
   PC renderer's rule (gs_draw.c, GsGpu_Draw), on the software rasteriser's vertices. Returns 1 if the vertices
   were moved (and the scissor may have been narrowed; the caller restores gs.scissor[ctx]). */
static int menu_layout(int ctx, Vertex *v, int n, int type) {
    uint64_t prim = gs.prim;
    uint32_t t0 = (uint32_t)gs.tex0[ctx];
    uint32_t tbp = t0 & 0x3FFF, tpsm = (t0 >> 20) & 0x3F;
    uint32_t zbp = (uint32_t)gs.zbuf[ctx] & 0x1FF;
    int tme = (int)((prim >> 4) & 1), fst = (int)((prim >> 8) & 1);
    int anchor = sMenuAnchor;
    float x0 = v[0].x, x1 = x0, y0 = v[0].y, y1 = y0, pivot = -1.0f;
    int i, whole, tex_is_target = 0;
    float narrow;

    if (!Port_IsWide()) {
        return 0;
    }
    if (sMenuMode) {
        if (!(((anchor == 9 || (anchor >= 11 && anchor <= 19) || anchor == 21) && Port_MenusWide()) ||
              (anchor == 7 && Port_PageAspectMilli() > 1340))) {
            return 0;
        }
    }
    whole = tme && tpsm == 1 && type == 6 && tbp / 32 == zbp; /* the cross-fade's picture */
    for (i = 0; i < sTargetCount; i++) {
        /* (the pages the effects draw in hold the HUD's sheets and the font too, uploaded over them) */
        if (sTargets[i].fbp == tbp / 32 && (tbp & 31) == 0 && sTargets[i].gen == gGsPageGen[tbp / 32]) {
            tex_is_target = 1;
            break;
        }
    }
    if (whole || tex_is_target) {
        return 0;
    }
    if (!(type == 6 || fst || anchor == 8 || (sMenuMode && anchor >= 9))) {
        return 0;
    }
    if ((uint32_t)(gs.frame[ctx] & 0x1FF) != (uint32_t)gGsMainFbp) {
        return 0;
    }
    for (i = 1; i < n; i++) {
        if (v[i].x < x0) { x0 = v[i].x; }
        if (v[i].x > x1) { x1 = v[i].x; }
        if (v[i].y < y0) { y0 = v[i].y; }
        if (v[i].y > y1) { y1 = v[i].y; }
    }
    if (type == 6 && !tme && y1 - y0 >= 400.0f) {
        pivot = -1.0f; /* a full-screen fill or fade: it fills */
    } else if ((anchor == 9 || anchor == 11 || anchor == 12 || anchor == 16 || anchor == 17 || anchor == 18 ||
                (anchor >= 13 && anchor <= 15 && (!tme || (sMenuFillWide && y1 >= 447.5f) || (y0 <= 0.5f && y1 >= 447.5f)))) &&
               x0 <= 0.5f && x1 >= 511.5f) {
        pivot = -1.0f; /* a piece as wide as the whole 4:3 screen: scenery or a tint over all of it */
    } else if (anchor == 9 || (anchor >= 11 && anchor <= 19) || anchor == 21) {
        /* A menu screen converted for widescreen: each part at its true shape about the middle, the left edge or
           the right edge; what fills the width is marked 10 and not narrowed. */
        pivot = anchor == 11 || anchor == 14 ? 0.0f : anchor == 12 || anchor == 15 ? 512.0f : 256.0f;
        if (anchor == 21) { /* (a split page: the edge of the half the piece is in) */
            pivot = x0 < 250.0f ? 0.0f : 512.0f;
        }
        {
            int corner = anchor == 16 || anchor == 17 || anchor == 18 || (anchor == 13 && x1 - x0 <= 260.0f && y1 <= 140.0f);
            if (anchor == 18 && sMenuEdgeTop == 1 && x0 >= 200.0f && x1 >= 511.5f && y1 - y0 >= 440.0f) {
                /* a character's page: the dark veil over the right of the 4:3 screen, from the picture's right edge
                   against the left edge at its true shape, to the right edge */
                float from = 256.0f * 1333.333f / (float)Port_AspectMilli();
                for (i = 0; i < n; i++) {
                    v[i].x = from + (v[i].x - x0) * (512.0f - from) / (x1 - x0);
                }
                pivot = -1.0f;
            } else if ((corner && y0 <= 8.0f && x0 >= 256.0f && x1 >= 511.5f) ||
                       (anchor == 17 && y1 <= 114.0f && x0 >= 256.0f)) {
                pivot = 512.0f; /* a page's piece from the top edge, in the right half against the edge */
            } else if (anchor == 17 && y1 - y0 > 100.0f) {
                pivot = -1.0f; /* the item shop's room: scenery in big pieces fills the width */
            } else if (anchor == 18 && sMenuEdgeTop == 1 && y1 <= 70.0f && (x0 <= 0.5f || x1 >= 511.5f)) {
                pivot = -1.0f; /* the band behind a character's title: its two halves across the width */
            } else if (anchor == 18 && sMenuEdgeTop == 1 && y0 >= 200.0f) {
                pivot = 256.0f;
            } else if (anchor == 18 && sMenuEdgeTop == 2 && x0 >= 100.0f && y0 < 340.0f && y1 <= 400.0f) {
                pivot = 512.0f; /* Character Reference's list: its window, body, scroll bar and frame, together (below: the message) */
            } else if (anchor == 18 && x1 >= 511.5f && x0 >= 200.0f) {
                pivot = 512.0f; /* a page's piece cut off at the right edge */
            } else if (anchor == 18 && x0 <= 0.5f && x1 <= 312.0f) {
                pivot = 0.0f;
            } else if (corner && y0 <= 8.0f && x1 <= 256.0f && x0 <= 0.5f) {
                pivot = 0.0f;
            }
            if (anchor == 11 && x0 >= 256.0f && x1 >= 511.5f) {
                pivot = 512.0f; /* a piece of a left column that lies in the right half against its edge */
            } else if (anchor == 12 && x1 <= 256.0f && x0 <= 0.5f) {
                pivot = 0.0f;
            }
        }
    } else if (x1 - x0 >= 480.0f && anchor != 5 && anchor != 6 && anchor != 8) {
        pivot = -1.0f; /* other screen-wide flashes and speed lines still reach the edges */
    } else if (anchor == 7) {
        pivot = 0.0f; /* the loading screens keep their left margin */
    } else if (anchor != 0) {
        pivot = (anchor == 1 || anchor == 5) ? 0.0f : (anchor == 2 || anchor == 6) ? 512.0f : 256.0f;
        if (anchor == 4) { /* a part without a fixed side (captions): the side it is on */
            float cx = (x0 + x1) * 0.5f;
            pivot = x1 <= 300.0f || cx < 180.0f ? 0.0f : x0 >= 212.0f || cx > 332.0f ? 512.0f : 256.0f;
        }
    } else {
        pivot = 256.0f; /* 2D outside the HUD (the pause menu, messages): one page about the middle */
    }
    if (pivot >= 0.0f) {
        narrow = 1333.333f / (float)Port_AspectMilli();
        for (i = 0; i < n; i++) {
            v[i].x = pivot + (v[i].x - pivot) * narrow + sMenuNudge;
            v[i].y += sMenuNudgeY;
        }
        {
            int sx0 = (int)(gs.scissor[ctx] & 0x7FF), sx1 = (int)((gs.scissor[ctx] >> 16) & 0x7FF);
            int sy0 = (int)((gs.scissor[ctx] >> 32) & 0x7FF), sy1 = (int)((gs.scissor[ctx] >> 48) & 0x7FF);
            if ((anchor == 9 || (anchor >= 11 && anchor <= 19) || anchor == 21) && (sx0 > 0 || sx1 < 511)) {
                /* the game's own clipping window (a roster's bar) is in 4:3 positions: narrow it about the same
                   point as the piece, or the cells moved out of it and were cut while scrolling */
                float a = (float)sx0, b = (float)(sx1 + 1);
                a = pivot + (a - pivot) * narrow;
                b = pivot + (b - pivot) * narrow;
                sx0 = (int)a;
                sx1 = (int)(b + 0.5f) - 1;
                if (sx1 < sx0) {
                    sx1 = sx0 - 1;
                }
                gs.scissor[ctx] = GS_SET_SCISSOR(sx0, sx1, sy0, sy1);
                Gs_DecodeScissor(gs.scissor[ctx], &gs.scissord[ctx]);
            }
            if ((anchor == 9 || (anchor >= 11 && anchor <= 19) || anchor == 21) && !sMenuFreeNow &&
                !(anchor == 13 && y1 - y0 >= 300.0f) && anchor != 19 &&
                !menu_piece_moving(&v[0], &v[n - 1], x0, x1, y1 - y0)) {
                /* what lies beyond the page's edge (plates sliding in) stays out of sight, as on the 4:3 screen */
                int lo = (int)(pivot - pivot * narrow);
                int hi = (int)(pivot + (512.0f - pivot) * narrow + 0.5f);
                if (sx0 < lo) {
                    sx0 = lo;
                }
                if (sx1 + 1 > hi) {
                    sx1 = hi - 1;
                }
                if (sx1 < sx0) {
                    sx1 = sx0 - 1;
                }
                gs.scissor[ctx] = GS_SET_SCISSOR(sx0, sx1, sy0, sy1);
                Gs_DecodeScissor(gs.scissor[ctx], &gs.scissord[ctx]);
            }
        }
        return 1;
    }
    return 0;
}
#endif

/* A vertex arrives (XYZ2 / XYZF2 with kick = 1, XYZ3 / XYZF3 with kick = 0). */
static void vertex(uint32_t x, uint32_t y, uint32_t z, int kick) {
    int seamHit = 0;
    int ctx = (gs.prim >> 9) & 1, type = gs.prim & 7;
    Target *sf;
    Vertex v;

    if (GS_NO_PICTURE && !(type == 6 && ((gs.frame[ctx] >> 16) & 0x3F) == 1)) {
        /* A frame that is only being re-run draws nothing, so its vertices are not even collected: all but the
           sprites into TEXTURE memory (the rectangle case below, which changes what later frames read). */
        return;
    }
    sStat[5]++;
    {
        /* Subtract the 12.4 offset in integers first: converting the 64-bit register fields to float
           has silently returned 0 in this toolchain, which left every vertex at raw/16. */
        uint32_t ofx = (uint32_t)gs.xyoffset[ctx] & 0xFFFFu;
        uint32_t ofy = (uint32_t)(gs.xyoffset[ctx] >> 32) & 0xFFFFu;
        int ix = (int)x - (int)ofx, iy = (int)y - (int)ofy;
        v.x = (float)ix / 16.0f;
        v.y = (float)iy / 16.0f;
    }
    v.z = z;
    {   /* a seam's vertex: where it was before the rounding (Port_SeamExact) */
        float fx, fy;
        if (sGpu && seam_exact(x, y, z, &fx, &fy)) {
            seamHit = 1;
            v.x = fx - (float)(gs.xyoffset[ctx] & 0xFFFF) / 16.0f;
            v.y = fy - (float)((gs.xyoffset[ctx] >> 32) & 0xFFFF) / 16.0f;
        }
    }
    v.r = gs.rgbaq & 0xFF; v.g = (gs.rgbaq >> 8) & 0xFF; v.b = (gs.rgbaq >> 16) & 0xFF; v.a = (gs.rgbaq >> 24) & 0xFF;
#if defined(PORT_PS3)
    { uint32_t ss = (uint32_t)gs.st; memcpy(&v.s, &ss, 4); }
#else
    memcpy(&v.s, &gs.st, 4);
#endif
    { uint32_t tt = (uint32_t)(gs.st >> 32); memcpy(&v.t, &tt, 4); }
    v.q = gs.q;
    v.u = gs.uv & 0x3FFF; v.v = (gs.uv >> 16) & 0x3FFF;
    if (gs.vcount < 3) {
        sVtxSeam[gs.vcount] = (uint8_t)seamHit;
        gs.vtx[gs.vcount++] = v;
    } else {
        sVtxSeam[0] = sVtxSeam[1];
        sVtxSeam[1] = sVtxSeam[2];
        sVtxSeam[2] = (uint8_t)seamHit;
        gs.vtx[0] = gs.vtx[1]; gs.vtx[1] = gs.vtx[2]; gs.vtx[2] = v;
    }
    gs.strip++;
    sf = target_get(gs.frame[ctx] & 0x1FF);
#if defined(PORT_PS3)
    sf->gen = gGsPageGen[gs.frame[ctx] & 0x1FF];
#endif
    {   /* BT3_GS_STOP=<n>: in the frame named by BT3_GS_FROM, draw only the first n primitives (to find what covers what) */
        static int stop = -1;
        static unsigned count, frame = 0xFFFFFFFFu;
        if (stop < 0) { stop = getenv("BT3_GS_STOP") != NULL ? atoi(getenv("BT3_GS_STOP")) : 0; }
        if (frame != sFrame) { frame = sFrame; count = 0; }
        /* counted in complete primitives, the unit of the BT3_GS_DUMP listing */
        if (kick && gs.vcount >= (type == 6 || type == 1 || type == 2 ? 2 : type == 0 ? 1 : 3)) { count++; }
        if (stop > 0 && (int)sFrame == sDrawFrom && count > (unsigned)stop) { kick = 0; }
    }
    if ((int)sFrame < sDrawFrom) {
        kick = 0; /* BT3_GS_FROM: uploads and state are processed, nothing is drawn yet */
    }
    if (kick && gs.vcount >= (type == 6 || type == 1 || type == 2 ? 2 : type == 0 ? 1 : 3)) {
        sCurPrim++; /* (the number the dump's "prim #" lines and PRIMTEX name) */
    }
    if (sDumpFrame == (int)sFrame && kick && gs.vcount >= (type == 6 || type == 1 || type == 2 ? 2 : type == 0 ? 1 : 3)) {
        const Vertex *p0 = &gs.vtx[0], *p1 = &gs.vtx[gs.vcount - 1];
        fprintf(stderr, "  prim #%u type %d ctx %d fbp %03x abe %d tme %d fst %d | (%.1f,%.1f)-(%.1f,%.1f) z %08x uv (%d,%d)-(%d,%d) st (%.3f,%.3f) q %.3f "
                        "rgba %02x%02x%02x%02x | tbp %04x psm %02x tw %d th %d cbp %04x | xyoff %d,%d scis %d..%d,%d..%d alpha %llx test %llx frame %llx zbuf %llx\n",
                sCurPrim, type, ctx, (unsigned)(gs.frame[ctx] & 0x1FF), (int)((gs.prim >> 6) & 1), (int)((gs.prim >> 4) & 1), (int)((gs.prim >> 8) & 1),
                p0->x, p0->y, p1->x, p1->y, p1->z, p0->u >> 4, p0->v >> 4, p1->u >> 4, p1->v >> 4, p1->s, p1->t, p1->q, p1->r, p1->g, p1->b, p1->a,
                (unsigned)(gs.tex0[ctx] & 0x3FFF), (unsigned)((gs.tex0[ctx] >> 20) & 0x3F), 1 << ((gs.tex0[ctx] >> 26) & 15),
                1 << ((gs.tex0[ctx] >> 30) & 15), (unsigned)((gs.tex0[ctx] >> 37) & 0x3FFF),
                (int)(gs.xyoffset[ctx] & 0xFFFF) >> 4, (int)((gs.xyoffset[ctx] >> 32) & 0xFFFF) >> 4,
                (int)(gs.scissor[ctx] & 0x7FF), (int)((gs.scissor[ctx] >> 16) & 0x7FF), (int)((gs.scissor[ctx] >> 32) & 0x7FF),
                (int)((gs.scissor[ctx] >> 48) & 0x7FF), (unsigned long long)gs.alpha[ctx], (unsigned long long)gs.test[ctx],
                (unsigned long long)gs.frame[ctx], (unsigned long long)gs.zbuf[ctx]);
        if ((gs.prim >> 4) & 1) {
            uint32_t tx = texel(ctx, 8, 8), cb = (uint32_t)((gs.tex0[ctx] >> 37) & 0x3FFF), cp = (uint32_t)((gs.tex0[ctx] >> 51) & 15);
            fprintf(stderr, "    tex: tbw %u cpsm %x csm %u csa %u tcc %u tfx %u texa %llx | texel(8,8) %08x | clut[0..3] %08x %08x %08x %08x\n",
                    (unsigned)((gs.tex0[ctx] >> 14) & 0x3F), cp, (unsigned)((gs.tex0[ctx] >> 55) & 1), (unsigned)((gs.tex0[ctx] >> 56) & 31),
                    (unsigned)((gs.tex0[ctx] >> 34) & 1), (unsigned)((gs.tex0[ctx] >> 35) & 3), (unsigned long long)gs.texa, tx,
                    vram_rw(cb, 1, cp, 0, 0, 0, 0), vram_rw(cb, 1, cp, 1, 0, 0, 0), vram_rw(cb, 1, cp, 2, 0, 0, 0), vram_rw(cb, 1, cp, 3, 0, 0, 0));
        }
    }
    /* BT3_GS_ZDUMP=<frame>: when that frame first draws through the depth tint's table (CLUT 0x3E64), write the
       depth page (512 x 448 words: depth in the low 24 bits, the byte the effects index on top) to zdump.bin */
    if (kick && type == 6 && gs.vcount == 2 && getenv("BT3_GS_ZDUMP") != NULL && (int)sFrame == atoi(getenv("BT3_GS_ZDUMP")) &&
        ((gs.tex0[ctx] >> 37) & 0x3FFF) == 0x3E64) {
        static int done;
        if (!done) {
            FILE *f = fopen("zdump.bin", "wb");
            uint32_t x, y;
            done = 1;
            for (y = 0; y < 448; y++) {
                for (x = 0; x < 512; x++) {
                    uint32_t w = Gs_VramRead(0xE0 * 32, 8, 0, x, y);
                    fwrite(&w, 4, 1, f);
                }
            }
            fclose(f);
        }
    }
    {
        const Vertex *vv = gs.vtx;
#if defined(PORT_PS3)
        Vertex tv[3];
        uint64_t scSave = 0;
        int laid = 0;

        if (kick && type != 0 && gs.vcount >= (type == 6 || type == 1 || type == 2 ? 2 : 3)) {
            int nv = type == 6 || type == 1 || type == 2 ? 2 : 3;

            memcpy(tv, gs.vtx, (size_t)nv * sizeof(Vertex));
            scSave = gs.scissor[ctx];
            laid = menu_layout(ctx, tv, nv, type == 6 ? 6 : type <= 2 ? 1 : 3);
            if (laid) {
                vv = tv;
            }
        }
#endif
        switch (type) {
        case 0: if (kick) { if (sGpu) { GsGpu_Draw(0, ctx, &v); } else if (gGs2d != NULL && gGs2d->point != NULL && gGs2d->point(ctx, &v)) { } else { pixel(sf, ctx, (int)v.x, (int)v.y, v.z, vcol(&v)); } } gs.vcount = 0; break;
        case 1: if (gs.vcount == 2) { if (kick) { if (sGpu) { GsGpu_Draw(1, ctx, vv); } else if (gGs2d != NULL && gGs2d->line != NULL && gGs2d->line(ctx, &vv[0], &vv[1])) { } else { draw_line(sf, ctx, &vv[0], &vv[1]); } } gs.vcount = 0; } break;
        case 2: if (gs.vcount == 2) { if (kick) { if (sGpu) { GsGpu_Draw(1, ctx, vv); } else if (gGs2d != NULL && gGs2d->line != NULL && gGs2d->line(ctx, &vv[0], &vv[1])) { } else { draw_line(sf, ctx, &vv[0], &vv[1]); } } gs.vtx[0] = gs.vtx[1]; gs.vcount = 1; } break;
        case 3: if (gs.vcount == 3) { if (kick) { if (sGpu && sVtxSeam[0] && sVtxSeam[1] && sVtxSeam[2] && sSeamWiden) { Vertex t[3] = {vv[0], vv[1], vv[2]}; seam_widen(t); GsGpu_Draw(3, ctx, t); } else if (sGpu) { GsGpu_Draw(3, ctx, vv); } else if (gGs2d != NULL && gGs2d->triangle != NULL && gGs2d->triangle(ctx, &vv[0], &vv[1], &vv[2])) { } else { draw_triangle(sf, ctx, &vv[0], &vv[1], &vv[2]); } } gs.vcount = 0; } break;
        case 4: if (gs.vcount == 3 && kick) { if (sGpu) { GsGpu_Draw(3, ctx, vv); } else if (gGs2d != NULL && gGs2d->triangle != NULL && gGs2d->triangle(ctx, &vv[0], &vv[1], &vv[2])) { } else { draw_triangle(sf, ctx, &vv[0], &vv[1], &vv[2]); } } break;
        case 5:
            if (gs.vcount == 3) {
                if (kick) { if (sGpu) { GsGpu_Draw(3, ctx, vv); } else if (gGs2d != NULL && gGs2d->triangle != NULL && gGs2d->triangle(ctx, &vv[0], &vv[1], &vv[2])) { } else { draw_triangle(sf, ctx, &vv[0], &vv[1], &vv[2]); } }
                gs.vtx[1] = gs.vtx[2]; /* fan: keep the first vertex */
                gs.vcount = 2;
            }
            break;
        case 6:
            if (gs.vcount == 2) {
                /* A rectangle drawn into TEXTURE memory (a page the game uploads to, addressed as a 64-pixel-wide
                   buffer): the game paints over its fighters' palettes this way, to give them all one alpha before the
                   see-through pass. That has to happen in GS memory, where the GPU back end reads palettes from. */
                uint32_t fb = (uint32_t)(gs.frame[ctx] & 0x1FF);
#if defined(PORT_PS3)
                /* (with a texture it is a step of the glow, in pages the menus uploaded to before: 24 of them in
                   software were 20 ms of a fight's frame) */
                if (kick && sGpu && gs.primd.texture) {
                    GsGpu_Draw(6, ctx, vv);
                } else
#endif
                if (kick && sGpu && ((gs.frame[ctx] >> 16) & 0x3F) == 1 && gGsPageGen[fb] != 0) {
#if defined(PORT_PS3)
                    uint32_t b;

                    for (b = 0; b < 64; b++) {
                        blk_change((fb * 32 + b) & 0x3FFF);
                    }
                    gGsUploads++;
#endif
#if defined(PORT_PS3)
                    if (!draw_sprite_pages(sf, ctx, &vv[0], &vv[1]))
#endif
                    draw_sprite(sf, ctx, &vv[0], &vv[1]);
                    gGsPageGen[fb]++;
                    gGsPageGen[(fb + 1) & 511]++;
                    gGsPageHash[fb] = page_mix(gGsPageHash[fb], 0x9E3779B97F4A7C15ull + gGsPageGen[fb]);
                    gGsPageHash[(fb + 1) & 511] =
                        page_mix(gGsPageHash[(fb + 1) & 511], 0xC2B2AE3D27D4EB4Full + gGsPageGen[(fb + 1) & 511]);
                } else if (kick) {
                    if (sGpu) { GsGpu_Draw(6, ctx, vv); } else if (gGs2d != NULL && gGs2d->sprite != NULL && gGs2d->sprite(ctx, &vv[0], &vv[1])) { } else { draw_sprite(sf, ctx, &vv[0], &vv[1]); }
                }
                gs.vcount = 0;
            }
            break;
        default: break;
        }
#if defined(PORT_PS3)
        if (laid) {
            gs.scissor[ctx] = scSave;
            Gs_DecodeScissor(scSave, &gs.scissord[ctx]);
        }
#endif
    }
}

/* ------------------------------------------------------------------------------------------------ registers */

static void transfer_begin(void) {
    if (sDumpFrame == (int)sFrame && (gs.trxdir & 3) != 0) {
        fprintf(stderr, "  transfer dir %u: sbp %04x sbw %u spsm %02x -> dbp %04x dbw %u dpsm %02x, from %u,%u to %u,%u size %ux%u\n",
                (unsigned)(gs.trxdir & 3), (unsigned)(gs.bitbltbuf & 0x3FFF), (unsigned)((gs.bitbltbuf >> 16) & 0x3F),
                (unsigned)((gs.bitbltbuf >> 24) & 0x3F), (unsigned)((gs.bitbltbuf >> 32) & 0x3FFF), (unsigned)((gs.bitbltbuf >> 48) & 0x3F),
                (unsigned)((gs.bitbltbuf >> 56) & 0x3F), (unsigned)(gs.trxpos & 0x7FF), (unsigned)((gs.trxpos >> 16) & 0x7FF),
                (unsigned)((gs.trxpos >> 32) & 0x7FF), (unsigned)((gs.trxpos >> 48) & 0x7FF), (unsigned)(gs.trxreg & 0xFFF),
                (unsigned)((gs.trxreg >> 32) & 0xFFF));
    }
    gs.transfer = (gs.trxdir & 3) == 0; /* only host -> GS */
    gs.tx = (gs.trxpos >> 32) & 0x7FF;
    gs.ty = (gs.trxpos >> 48) & 0x7FF;
    gs.tw = gs.trxreg & 0xFFF;
    gs.th = (gs.trxreg >> 32) & 0xFFF;
    gs.tpos = 0;
    if (sDumpFrame == (int)sFrame) {
        fprintf(stderr, "  upload dbp %04x dbw %u psm %02x at %u,%u size %ux%u\n", (unsigned)((gs.bitbltbuf >> 32) & 0x3FFF),
                (unsigned)((gs.bitbltbuf >> 48) & 0x3F), (unsigned)((gs.bitbltbuf >> 56) & 0x3F), gs.tx, gs.ty, gs.tw, gs.th);
    }
}

static uint64_t now_ns(void); /* (below) */

/* The 8 KB pages an upload's rectangle can touch, as a conservative range. The pages of a buffer are a grid
   (page width and height by pixel format, `dbw` pages across one row of pages), not a linear function of y:
   the earlier row-bytes estimate missed pages of buffers wider than one page. */
static void upload_page_range(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t tx, uint32_t ty, uint32_t tw, uint32_t th,
                              uint32_t *first, uint32_t *last) {
    uint32_t bits = (uint32_t)Gs_PsmBits(dpsm);
    uint32_t pw = bits >= 16 ? 64u : 128u;                            /* pixels across one page */
    uint32_t ph = bits == 32 ? 32u : bits == 16 ? 64u : bits == 8 ? 64u : 128u; /* rows in one page */
    uint32_t ppr = ((dbw ? dbw : 1u) * 64u) / pw;                     /* pages across one row of pages */

    if (ppr == 0) {
        ppr = 1;
    }
    *first = dbp / 32u + (ty / ph) * ppr + (tx / pw);
    *last = dbp / 32u + ((ty + (th ? th : 1u) - 1u) / ph) * ppr + ((tx + (tw ? tw : 1u) - 1u) / pw);
}

/* A 64-bit hash of an upload's bytes. The menus stream several megabytes of textures to the GS every frame; the
   hash lets an upload whose bytes did not change (and whose pages nothing else has written since) be skipped. */
static uint64_t hash_bytes64(const uint8_t *p, uint32_t n) {
    uint64_t a = 0x9E3779B97F4A7C15ull, b = 0xC2B2AE3D27D4EB4Full, v;
    uint32_t i;

    for (i = 0; i + 16 <= n; i += 16) {
        memcpy(&v, p + i, 8);
        a = (a ^ v) * 0x9FB21C651E98DF25ull;
        a ^= a >> 32;
        memcpy(&v, p + i + 8, 8);
        b = (b ^ v) * 0x9FB21C651E98DF25ull;
        b ^= b >> 32;
    }
    for (; i < n; i++) {
        a = (a ^ p[i]) * 0x100000001B3ull;
    }
    v = (a ^ (b << 29 | b >> 35)) * 0x9FB21C651E98DF25ull;
    return v ^ (v >> 32);
}

/* The last upload at each of a few (address, geometry, source-position) keys: its source hash and the page
   generations after it. The same bytes again while those pages are untouched: nothing to write. */
typedef struct {
    int valid;
    uint32_t dbp, dbw, dpsm, tx, ty, tw, th, tpos, bytes;
    uint64_t hash, gen;
    uint32_t changed; /* frames in a row this key was re-sent with different bytes */
} UpKey;
#define UPLOAD_SLOTS 512
static UpKey sUpCache[UPLOAD_SLOTS];
static uint64_t sUpSeq; /* one per upload: see the hash skip below */

#if defined(PORT_PS3)
/* An upload while the RSX draws (above). Those of the game are whole pictures of 32 bits a pixel, but for the palettes
   of 16 colours, a quarter of a block. */
static void up_note(const uint8_t *p, uint32_t bytes, uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t bits) {
    uint32_t bw = dbw != 0 ? dbw : 1, total = gs.tw * gs.th, first, last, x, y, i;

    upload_page_range(dbp, dbw, bits == 24 ? 0 : dpsm, gs.tx, gs.ty, gs.tw, gs.th, &first, &last); /* (it takes 24 bits' pages for 128 rows high) */
    last += (dbp & 31) != 0; /* from the middle of a page its blocks go on into the next one */
    if (dpsm == 1 && dbp / 32 == gs.zbufd[0].zbp) {
        gs.tpos = total; /* the frame a cut fades from, in every step of the fade: gs_rsx3d.c has it as it drew it */
    } else if (dpsm == 0 && gs.tpos == 0 && bytes / 4 >= total && ((gs.tx | gs.ty | gs.tw | gs.th) & 7) == 0 && ((uintptr_t)p & 15) == 0) {
        for (y = gs.ty; y < gs.ty + gs.th; y += 8, p += gs.tw * 32) {
            uint32_t row = dbp + (y >> 5) * 32 * bw;

            for (x = 0; x < gs.tw; x += 8) {
                uint32_t at = gs.tx + x, blk = (row + (at >> 6) * 32 + kBlock32[(y >> 3) & 3][(at >> 3) & 7]) & 0x3FFF;

                sBlkNew[blk].src = (uint32_t)(uintptr_t)p + x * 4; /* (a program's addresses have 32 bits) */
                sBlkNew[blk].stride = gs.tw * 4;
                sPageNew[blk / 32] = 1;
                sPageFrom[blk / 32].list = 0;
            }
        }
        p -= total * 4;
        for (y = (gs.ty + 31) & ~31u; (dbp & 31) == 0 && y + 32 <= gs.ty + gs.th; y += 32) { /* the pages it filled */
            for (x = (gs.tx + 63) & ~63u; x + 64 <= gs.tx + gs.tw; x += 64) {
                uint32_t page = (dbp / 32 + (y >> 5) * bw + (x >> 6)) & 511;

                sPageFrom[page].src = (uint32_t)(uintptr_t)p + ((y - gs.ty) * gs.tw + x - gs.tx) * 4;
                sPageFrom[page].stride = gs.tw * 4;
                sPageFrom[page].list = sUpList;
            }
        }
        gs.tpos = total;
        if (!sUpInList) {
            up_settle();
        }
    } else {
        x = gs.tpos % gs.tw;
        y = gs.tpos / gs.tw;
        for (i = 0; i * bits < bytes * 8 && gs.tpos < total; i++, gs.tpos++) {
            const uint8_t *q = p + i * bits / 8;
            uint32_t c = q[0];

            switch (bits) {
            case 32: c |= (uint32_t)q[3] << 24; /* fallthrough */
            case 24: c |= (uint32_t)q[2] << 16; /* fallthrough */
            case 16: c |= (uint32_t)q[1] << 8; break;
            case 4: c = (c >> ((i & 1) * 4)) & 15; break;
            default: break;
            }
            vram_rw(dbp, dbw, dpsm, gs.tx + x, gs.ty + y, 1, c);
            if (++x == gs.tw) {
                x = 0;
                y++;
            }
        }
    }
    for (i = first; i <= last; i++) {
        gGsPageGen[i & 511]++;
    }
    gGsUploads++;
}
#endif

static void transfer_data(const uint8_t *p, uint32_t bytes) {
    uint32_t dbp = (gs.bitbltbuf >> 32) & 0x3FFF, dbw = (gs.bitbltbuf >> 48) & 0x3F, dpsm = (gs.bitbltbuf >> 56) & 0x3F;
    uint32_t bits, total, i;
    int skipMirror = 0; /* N2: this upload's mirror write is deferred to the native path */
#if defined(PORT_PS3)
    uint64_t h = 0, content = 0;
    int part;
    UpKey *upEntry = NULL;
    uint32_t upFirst = 0, upLast = 0, upTpos0;
    int fbpic; /* a picture straight into a display buffer (the menus' background movie): never cached */
    int sameContent = 0; /* this upload's bytes equal the last ones at its key, though its pages moved */
#endif

    if (!gs.transfer || gs.tw == 0) {
#if defined(PORT_PS3)
        if (perf_log_on() && sFrame == 850 && dbp == 0x3000 && sUpDbg3000 < 60) {
            fprintf(stderr, "bt3: UP3000 SKIP transfer=%d tw=%u th=%u psm=%02x bytes=%u\n",
                    gs.transfer, gs.tw, gs.th, dpsm, bytes);
            fflush(stderr);
            sUpDbg3000++;
        }
#endif
        return;
    }
#if defined(PORT_PS3)
    /* Testing hooks ("dump_arm"/"bg_arm" files in the game directory) are gone: the corruption they were
       added for is fixed, and probing the files every 15 frames cost three failed sys_fs_open calls a frame
       on RPCS3 (and a warning line each in its log). */
    if (sTexDumpArmed && sFrame > sTexDumpFrame) {
        sTexDumpArmed = 0;
    }
    part = ListPart(PART_UPLOAD);
    upTpos0 = gs.tpos;
#endif
    /* A picture uploaded straight into a display buffer (the movies: page 0, 512 wide, the second buffer 448 lines
       down): the GPU back end has to copy it from GS memory into that buffer's texture at the end of the frame. */
    if (dbp == 0 && dbw == 8 && Gs_PsmBits(dpsm) == 32) {
        unsigned bit = gs.ty < 448 ? 1u : 2u;
        if (!(gGsFbUploads & bit) && sGpu) {
            GsGpu_FbUpload(bit == 2); /* its place among the frame's draws: after the clear, before a fade */
        }
        gGsFbUploads |= bit;
    }
    bits = (uint32_t)Gs_PsmBits(dpsm);
    total = gs.tw * gs.th;
#if defined(PORT_PS3)
    fbpic = dbp == 0 && dbw == 8 && bits == 32;
    {   /* where the upload traffic goes: the menus re-send most of their textures every frame, and the format
           tells whether that is a picture stream or the same small paletted textures. */
        unsigned k = bits == 4 ? 0 : bits == 8 ? 1 : bits == 16 ? 2 : 3;
        sUpBytesFmt[k] += bytes;
        if (bytes >= 65536) {
            sUpBigCount++;
            sUpBigBytes += bytes;
        }
    }
#endif
#if defined(PORT_PS3)
    if (sGpu) {
        sUpCalls++;
        sUpBytes += bytes;
        up_note(p, bytes, dbp, dbw, dpsm, bits);
        ListPart(part);
        return;
    }
    {   /* An upload whose bytes are the ones already in GS memory: skip it (and leave the pages' generations
           alone, so the decoded textures of the fast path stay valid). The menus stream the same texture data
           to the same addresses in every frame. */
        uint32_t first, last, slot;
        uint64_t gen;
        UpKey *e;
        int same_key, skiphash;

        upload_page_range(dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th, &first, &last);
        last += (dbp & 31) != 0; /* from the middle of a page its blocks go on into the next one: another texture there
                                    broke a quarter of this one, and sent again it was taken for unchanged */
        gen = fast_pages_gen(first, last - first + 1);
        slot = (dbp * 131u) ^ (dbw * 17u) ^ (dpsm * 7u) ^ (gs.tx * 3u) ^ (gs.ty * 5u) ^
               (gs.tw * 11u) ^ (gs.th * 13u) ^ (gs.tpos * 19u) ^ bytes;
        e = &sUpCache[slot & (UPLOAD_SLOTS - 1)];
        sUpCalls++;
        sUpBytes += bytes;
        same_key = e->valid && e->dbp == dbp && e->dbw == dbw && e->dpsm == dpsm && e->tx == gs.tx &&
                   e->ty == gs.ty && e->tw == gs.tw && e->th == gs.th && e->tpos == gs.tpos && e->bytes == bytes;
        /* N2: a streamed 32-bit menu tile whose previous frame was fully claimed by the native path does
           not need the eager mirror write, and its hash would only tell us what we already know (it is
           re-sent because it changed). */
        skipMirror = same_key && up_source_skip_mirror(dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th,
                                                       upTpos0, bytes, fbpic);
        /* The movie pictures change every frame, so hashing them (3 MB, 2 ms) only to find them changed is
           wasted; a value that changes per frame makes the cache miss without reading the data. The menus
           stream their background the same way, to the same addresses, so a key that has changed several
           frames in a row stops being hashed (uploading is always safe; only the chance to skip is lost).
           Every 32nd frame it is hashed again, so a picture that settles costs nothing but is still caught. */
        skiphash = !fbpic && same_key && e->changed >= 6 && (sFrame & 31u) != 0;
        if (skipMirror) {
            /* A unique value per deferred upload: the page generations must change (the pixels did), and
               this entry is never a hit anyway. Avoids reading the 128-256 KB of source just to learn it
               differs. */
            h = page_mix(((uint64_t)sFrame << 20) ^ ++sUpSeq, bytes);
        } else if (skiphash) {
            /* The bytes change every frame, so the pages' generation has to change with them. A constant here
               gave every streamed picture the same generation, and the decode cache then drew the first one
               for all of them (bands of old background, grey faces). Unique per upload, so two pictures sent
               to the same pages in one frame cannot share a generation either. */
            h = page_mix(((uint64_t)sFrame << 20) ^ ++sUpSeq, bytes);
        } else if (fbpic) {
            h = page_mix((uint64_t)sFrame * 0x9E3779B97F4A7C15ull, bytes);
        } else {
            ListPart(PART_HASH);
            h = hash_bytes64(p, bytes);
            ListPart(PART_UPLOAD);
        }
        /* The texture cache keys an expansion by the bytes themselves, not by this upload event: several
           static pictures take turns in the menus' scratch block, and any one of them re-sent unchanged must
           keep its expansion. A skipped mirror write still needs the real hash for that identity. */
        content = h;
        if ((skipMirror || skiphash) && !fbpic) {
            ListPart(PART_HASH);
            content = hash_bytes64(p, bytes);
            ListPart(PART_UPLOAD);
        }
        if (same_key) {
            /* N1: the record's serial is the texture-slot identity. The page generation also moves when a
               different upload touches the same pages, so it must not invalidate a texture whose own bytes
               did not change: only the content hash decides that. */
            sameContent = !fbpic && !skiphash && e->hash == h;
            if (sameContent && e->gen == gen) { /* (the movies change every frame: see the movie-chunk corruption) */
                uint32_t used = (uint32_t)((uint64_t)bytes * 8u / bits);
                if (used > total - gs.tpos) {
                    used = total - gs.tpos;
                }
                gs.tpos += used;
                sUpHits++;
                sUpHitBytes += bytes;
                e->changed = 0;
                if (sFrame == 1200 && bytes >= 65536) {
                    fprintf(stderr, "bt3: UPLOAD hit  dbp=%04x dbw=%u psm=%02x tx=%u ty=%u tw=%u th=%u tpos=%u bytes=%u\n",
                            dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th, gs.tpos, bytes);
                    fflush(stderr);
                }
                /* The mirror already holds these bytes; keep (or make) the direct-source record pointed
                   at the source just offered (the game may have moved the same data to another buffer),
                   and mark its blocks so a record recycled since the upload is restored. */
                {
                    UpSource *touched = up_source_touch(dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th,
                                                        upTpos0, bytes, p, h);

                    if (touched != NULL) {
                        uint32_t b, blocks = (bytes + 255u) / 256u;

                        for (b = 0; b < blocks; b++) {
                            sUpBlockWriter[(dbp + b) & 0x3FFF] = touched->serial;
                        }
                    }
                }
                if (perf_log_on() && sFrame == 850 && dbp == 0x3000 && sUpDbg3000 < 60) {
                    fprintf(stderr, "bt3: UP3000 HIT dbw=%u psm=%02x tw=%u th=%u bytes=%u\n",
                            dbw, dpsm, gs.tw, gs.th, bytes);
                    fflush(stderr);
                    sUpDbg3000++;
                }
                ListPart(part);
                return;
            }
            if (skiphash || e->hash != h) {
                sUpChanged++;
                if (e->changed < 4096u) {
                    e->changed++;
                }
                if (sFrame == 1200 && bytes >= 65536) {
                    fprintf(stderr, "bt3: UPLOAD chg  dbp=%04x dbw=%u psm=%02x tx=%u ty=%u tw=%u th=%u tpos=%u bytes=%u\n",
                            dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th, gs.tpos, bytes);
                    fflush(stderr);
                }
            } else {
                sUpGen++;
                e->changed = 0;
                if (sFrame == 1200 && bytes >= 65536) {
                    fprintf(stderr, "bt3: UPLOAD gen  dbp=%04x dbw=%u psm=%02x tx=%u ty=%u tw=%u th=%u tpos=%u bytes=%u\n",
                            dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th, gs.tpos, bytes);
                    fflush(stderr);
                }
            }
        } else {
            sUpNew++;
            if (sFrame == 1200 && bytes >= 65536) {
                fprintf(stderr, "bt3: UPLOAD new  dbp=%04x dbw=%u psm=%02x tx=%u ty=%u tw=%u th=%u tpos=%u bytes=%u\n",
                        dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th, gs.tpos, bytes);
                fflush(stderr);
            }
        }
        e->valid = 0;
        /* Reset the counter: keeping it made a stream that changed every frame stop being hashed
           (the skip above), but every skipped hash then looked like a change and re-decoded the
           texture. On the console that cost far more than the hash it saved (mode selection fell
           from ~30 to ~15 FPS), so the upload is hashed every frame again. */
        e->changed = 0;
        e->dbp = dbp;
        e->dbw = dbw;
        e->dpsm = dpsm;
        e->tx = gs.tx;
        e->ty = gs.ty;
        e->tw = gs.tw;
        e->th = gs.th;
        e->tpos = upTpos0; /* the key identifies the transfer by where it starts */
        e->bytes = bytes;
        e->hash = h;
        upEntry = e;
        upFirst = first;
        upLast = last;
    }
#endif
#if defined(PORT_PS3)
    /* The main menu's background: eight 256x128 32-bit picture tiles uploaded to 0x3000, each drawn right
       after its upload. Dump the game's source bytes, the VRAM before, and (after the write loop) the VRAM
       after, for the first eight of them: a band that is already in the source means the game's data is
       wrong, a band only in "after" means the upload is wrong, and a band in "before" that matches the
       screen means the draw reads the previous tile (a sync problem). */
    if (sUpDumpArmed && sUpDumpN < 40 && bits == 32 && bytes >= 32768) {
        char name[96];
        FILE *fs;

        sUpDumpDbp = dbp;
        sUpDumpDbw = dbw;
        sUpDumpPsm = dpsm;
        sUpDumpTx = gs.tx;
        sUpDumpTy = gs.ty;
        sUpDumpTw = gs.tw;
        sUpDumpTh = gs.th;
        sUpDumpAfter = 1;
        UPDUMP_NAME("tile%02d_src.bin", sUpDumpN);
        fs = fopen(name, "wb");
        if (fs != NULL) {
            fwrite(p, 1, bytes, fs);
            fclose(fs);
        }
        UPDUMP_NAME("tile%02d_before.bin", sUpDumpN);
        up_dump_rgba(name, dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th);
        fprintf(stderr, "bt3: UPDUMP %d dbp=%04x dbw=%u psm=%02x tx=%u ty=%u tw=%u th=%u bytes=%u frame=%u\n",
                sUpDumpN, dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th, bytes, (unsigned)sFrame);
        fflush(stderr);
    }
#endif
    /* The formats textures and palettes come in, a row at a time with the tables (the game uploads the stage's
       textures again and again in every frame: this loop was a quarter of the renderer's time). The same writes
       as vram_rw makes. The byte order of the source is the PS2's (a word is p[0] in the low byte), so the
       stores assemble the host's words instead of copying bytes, which works on big-endian hosts too. */
    if (skipMirror) {
        /* N2: the native path will decode this rectangle from the source just recorded; the soft path
           materialises the blocks from that record if it ever needs them. */
        uint32_t used = (uint32_t)((uint64_t)bytes * 8u / bits);

        if (gs.tpos >= total) {
            used = 0;
        } else if (used > total - gs.tpos) {
            used = total - gs.tpos;
        }
        gs.tpos += used;
        sUpSkipCalls++;
        sUpSkipBytes += bytes;
    } else {
    i = 0;
    if (dpsm == 0x00 || dpsm == 0x02 || dpsm == 0x0A || dpsm == 0x13 || dpsm == 0x14) {
        uint32_t bw = dbw ? dbw : 1, count = bytes * 8 / bits;
        uint8_t *vram8 = (uint8_t *)sVram;
        while (i < count && gs.tpos < total) {
            uint32_t col = gs.tpos % gs.tw, y = gs.ty + gs.tpos / gs.tw, x = gs.tx + col, run = gs.tw - col, j;
            if (run > count - i) {
                run = count - i;
            }
            if (dpsm == 0x13) {
                const uint16_t *in = sIn8[y & 63];
                uint32_t base = (dbp + (y >> 6) * 32 * (bw >> 1)) << 8;
                for (j = 0; j < run; j++, x++) {
                    vram8[(base + ((x >> 7) << 13) + in[x & 127]) & 0x3FFFFF] = p[i + j];
                }
            } else if (dpsm == 0x14) {
                const uint16_t *in = sIn4[y & 127];
                uint32_t base = (dbp + (y >> 7) * 32 * (bw >> 1)) << 9;
                for (j = 0; j < run; j++, x++) {
                    uint32_t a = base + ((x >> 7) << 14) + in[x & 127], k = i + j;
                    uint8_t *b = &vram8[(a >> 1) & 0x3FFFFF];
                    uint32_t c = (p[k >> 1] >> ((k & 1) * 4)) & 15;
                    *b = (a & 1) ? (uint8_t)((*b & 0x0F) | c << 4) : (uint8_t)((*b & 0xF0) | c);
                }
            } else if (dpsm == 0x00) {
                const uint16_t *in = sIn32[y & 31];
                uint32_t base = (dbp + (y >> 5) * 32 * bw) << 6;
                const uint8_t *q = &p[i * 4];

                j = 0;
                /* In this format the page's column table pairs pixels: x = 0, 1 lie at words 0, 1, x = 2, 3 at
                   4, 5, and so on. Move an odd leading pixel alone, then eight source bytes (two words) at a
                   time with one 64-bit byte swap. */
                if ((x & 1) && j < run) {
                    uint32_t v;

                    memcpy(&v, q, 4);
#if defined(PORT_PS3)
                    v = __builtin_bswap32(v);
#endif
                    sVram[(base + ((x >> 6) << 11) + in[x & 63]) & 0xFFFFF] = v;
                    j++;
                    x++;
                }
                for (; j + 1 < run; j += 2, x += 2) {
                    uint64_t v;
                    uint32_t *dst;

                    memcpy(&v, q + j * 4, 8);
#if defined(PORT_PS3)
                    v = __builtin_bswap64(v);
#endif
                    dst = &sVram[(base + ((x >> 6) << 11) + in[x & 63]) & 0xFFFFF];
                    dst[0] = (uint32_t)v;
                    dst[1] = (uint32_t)(v >> 32);
                }
                for (; j < run; j++, x++) {
                    /* The source word is the PS2's (little-endian) 32-bit colour: one load and a byte swap
                       instead of four byte loads and shifts (the movie pictures are 32-bit and go straight
                       into a display buffer). */
                    uint32_t v;

                    memcpy(&v, q + j * 4, 4);
#if defined(PORT_PS3)
                    v = __builtin_bswap32(v);
#endif
                    sVram[(base + ((x >> 6) << 11) + in[x & 63]) & 0xFFFFF] = v;
                }
            } else {
                const uint16_t *in = sIn16[dpsm == 0x0A][y & 63];
                uint32_t base = (dbp + (y >> 6) * 32 * bw) << 7;
                for (j = 0; j < run; j++, x++) {
                    uint32_t a = (base + ((x >> 6) << 12) + in[x & 63]) & 0x1FFFFF;
                    uint32_t *w = &sVram[a >> 1];
                    uint32_t v;

                    memcpy(&v, &p[(i + j) * 2], 2);
#if defined(PORT_PS3)
                    v = (uint32_t)__builtin_bswap16((uint16_t)v);
#endif
                    *w = (a & 1) ? (*w & 0xFFFFu) | v << 16 : (*w & 0xFFFF0000u) | v;
                }
            }
            i += run;
            gs.tpos += run;
        }
    }
    for (; i * bits < bytes * 8 && gs.tpos < total; gs.tpos++, i++) {
        uint32_t x = gs.tx + gs.tpos % gs.tw, y = gs.ty + gs.tpos / gs.tw, c;

        switch (bits) {
        case 32: c = p[i * 4] | p[i * 4 + 1] << 8 | p[i * 4 + 2] << 16 | (uint32_t)p[i * 4 + 3] << 24; break;
        case 24: c = p[i * 3] | p[i * 3 + 1] << 8 | p[i * 3 + 2] << 16; break;
        case 16: c = p[i * 2] | p[i * 2 + 1] << 8; break;
        case 8: c = p[i]; break;
        default: c = (p[i / 2] >> ((i & 1) * 4)) & 15; break;
        }
        vram_rw(dbp, dbw, dpsm, x, y, 1, c);
    }
    }
#if defined(PORT_PS3)
    if (sUpDumpAfter) {
        char name[64];
        UPDUMP_NAME("tile%02d_after.bin", sUpDumpN);
        up_dump_rgba(name, sUpDumpDbp, sUpDumpDbw, sUpDumpPsm, sUpDumpTx, sUpDumpTy, sUpDumpTw, sUpDumpTh);
        sUpDumpAfter = 0;
        sUpDumpN++;
        if (sUpDumpN >= 40) {
            sUpDumpArmed = 0;
            fprintf(stderr, "bt3: UPDUMP done\n");
            fflush(stderr);
        }
    }
#endif
    /* which pages changed: every page the rectangle can touch (pages are 8 KB = 32 blocks) */
    {
        uint32_t first, last;
#if defined(PORT_PS3)
        uint32_t writer = 0;
        UpSource *rec;

        first = upFirst;
        last = upLast;
        /* N1: remember the source of a full-block paletted upload, and who wrote each page (0: an upload
           the direct decode cannot describe, which invalidates older records overlapping these pages).
           A gen-only mismatch means the bytes are the same as the record's, so keep its serial (the
           backend's expansion is still valid) and just refresh the source pointer. */
        rec = sameContent ? up_source_touch(dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th, upTpos0, bytes, p, content)
                          : up_source_put(dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th, upTpos0, bytes, p, content);
        if (rec != NULL) {
            writer = rec->serial;
        }
        if (perf_log_on() && sFrame == 850 && dbp == 0x3000 && sUpDbg3000 < 60) {
            fprintf(stderr, "bt3: UP3000 dbw=%u psm=%02x tx=%u ty=%u tw=%u th=%u tpos0=%u bytes=%u rec=%d src=%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x\n",
                    dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th, upTpos0, bytes, rec != NULL,
                    p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7],
                    p[8], p[9], p[10], p[11], p[12], p[13], p[14], p[15]);
            fflush(stderr);
            sUpDbg3000++;
        }
#else
        upload_page_range(dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th, &first, &last);
#endif
        for (i = first; i <= last; i++) {
            gGsPageGen[i & 511]++;
#if defined(PORT_PS3)
            gGsUploads++;
            /* The page's content hash: the hash of the last upload that covered it. (A rolling mix made the
               hash depend on the history: an overlapping 32-bit upload followed by the same 8-bit texture
               produced a new hash every frame, so every decoded texture was thrown away. Last-writer-wins
               restores the same hash when the same bytes are written again; the upload cache still detects a
               real overwrite because its generation is this hash.) */
            gGsPageHash[i & 511] = h ^ (uint64_t)(i * 0x9E3779B9u);
#endif
        }
#if defined(PORT_PS3)
        {
            uint32_t b, blocks = (bytes + 255u) / 256u;

            for (b = 0; b < blocks; b++) {
                uint32_t blk = (dbp + b) & 0x3FFF;

                sUpBlockWriter[blk] = writer;
                /* A deferred write leaves the mirror without these bytes until the soft path asks. */
                sUpSkipped[blk] = (uint8_t)(skipMirror && writer != 0);
            }
        }
        if (upEntry != NULL) {
            upEntry->gen = fast_pages_gen(upFirst, upLast - upFirst + 1);
            upEntry->valid = 1;
        }
#endif
    }
#if defined(PORT_PS3)
    ListPart(part);
#endif
}

/* PRMODECONT.AC = 1: the attributes (shading, texturing, fogging, blending, ...) are PRIM's own; AC = 0: they come
   from PRMODE and PRIM only gives the primitive type. The game switches to PRMODE for its shadow passes. */
static void prim_update(void) {
    gs.prim = (gs.prmodecont & 1) ? gs.primRaw : (gs.primRaw & 7) | (gs.prmode & 0x7F8);
    Gs_DecodePrim(gs.prim, &gs.primd);
}

static void reg_write(uint32_t addr, uint64_t d) {
    sStat[4]++;
    if (sDumpFrame == (int)sFrame && (addr == 0x4C || addr == 0x4D || addr == 0x18 || addr == 0x19 || addr == 0x40 || addr == 0x41 ||
                                       addr == 0x4E || addr == 0x4F || addr == 0x1A || addr == 0x1B)) {
        fprintf(stderr, "  reg %02x = %llx\n", addr, (unsigned long long)d);
    }
    switch (addr) {
    case 0x00: gs.primRaw = d; prim_update(); gs.vcount = 0; gs.strip = 0; break;
    case 0x01: gs.rgbaq = d; { uint32_t q = (uint32_t)(d >> 32); memcpy(&gs.q, &q, 4); } break;
    case 0x02: gs.st = d; break;
    case 0x03: gs.uv = d; break;
    case 0x04: vertex(d & 0xFFFF, (d >> 16) & 0xFFFF, (uint32_t)((d >> 32) & 0xFFFFFF), 1); break;
    case 0x05: vertex(d & 0xFFFF, (d >> 16) & 0xFFFF, (uint32_t)(d >> 32), 1); break;
    case 0x06: case 0x07: gs.tex0[addr - 6] = d; Gs_DecodeTex0(d, &gs.tex0d[addr - 6]); break;
    case 0x08: case 0x09: gs.clamp[addr - 8] = d; break;
    case 0x0C: vertex(d & 0xFFFF, (d >> 16) & 0xFFFF, (uint32_t)((d >> 32) & 0xFFFFFF), 0); break;
    case 0x0D: vertex(d & 0xFFFF, (d >> 16) & 0xFFFF, (uint32_t)(d >> 32), 0); break;
    case 0x14: case 0x15: gs.tex1[addr - 0x14] = d; Gs_DecodeTex1(d, &gs.tex1d[addr - 0x14]); break;
    case 0x16: case 0x17:
        gs.tex0[addr - 0x16] = (gs.tex0[addr - 0x16] & ~0x1FFFFFE003F00000ull) | (d & 0x1FFFFFE003F00000ull); /* TEX2: PSM and CLUT fields */
        Gs_DecodeTex0(gs.tex0[addr - 0x16], &gs.tex0d[addr - 0x16]);
        break;
    case 0x18: case 0x19:
#if defined(PORT_PS3)
        { static unsigned xy = 0; if (xy < 12) { xy++; fprintf(stderr, "bt3: XYOFFSET[%u] frame=%u = %016llx\n", addr - 0x18, sFrame, (unsigned long long)d); fflush(stderr); } }
#endif
        gs.xyoffset[addr - 0x18] = d;
        break;
    case 0x1A: gs.prmodecont = d; prim_update(); break;
    case 0x1B: gs.prmode = d; prim_update(); break;
    case 0x3B: gs.texa = d; break;
    case 0x40: case 0x41: gs.scissor[addr - 0x40] = d; Gs_DecodeScissor(d, &gs.scissord[addr - 0x40]); break;
    case 0x42: case 0x43: gs.alpha[addr - 0x42] = d; Gs_DecodeAlpha(d, &gs.alphad[addr - 0x42]); break;
    case 0x47: case 0x48: gs.test[addr - 0x47] = d; Gs_DecodeTest(d, &gs.testd[addr - 0x47]); break;
    case 0x4A: case 0x4B: gs.fba[addr - 0x4A] = d & 1; break;
    case 0x4C: case 0x4D:
#if defined(PORT_PS3)
        { static int sdbg = 0; if (sdbg < 5) { sdbg++; fprintf(stderr, "bt3: reg_write FRAME=%llx\n", (unsigned long long)d); fflush(stderr); } }
#endif
        gs.frame[addr - 0x4C] = d;
        Gs_DecodeFrame(d, &gs.framed[addr - 0x4C]);
        break;
    case 0x4E: case 0x4F: gs.zbuf[addr - 0x4E] = d; Gs_DecodeZbuf(d, &gs.zbufd[addr - 0x4E]); break;
    case 0x50: gs.bitbltbuf = d; break;
    case 0x51: gs.trxpos = d; break;
    case 0x52: gs.trxreg = d; break;
    case 0x53: gs.trxdir = d; transfer_begin(); break;
    case 0x61: sFinish = 1; break; /* the port's end-of-display-list marker (GS_FINISH in Dma_Flush) */
    case 0x7F: /* not a GS register: the port's marker (gs_marker.c) */
#if defined(PORT_PS3)
        menu_marker((int)d);
#else
        if (sGpu) { GsGpu_Native((int)d); }
#endif
        break;
    default: break;
    }
}

void Gs_RegWrite(uint32_t addr, uint64_t d) {
    reg_write(addr, d);
}

int GsGpu_Enabled(void) {
    return sGpu;
}

/* ------------------------------------------------------------------------------------------------ GIF */

#if defined(PORT_PS3)
static inline uint64_t bswap64(uint64_t v) {
    return ((v & 0x00000000000000FFull) << 56) | ((v & 0x000000000000FF00ull) << 40) |
           ((v & 0x0000000000FF0000ull) << 24) | ((v & 0x00000000FF000000ull) << 8) |
           ((v & 0x000000FF00000000ull) >> 8) | ((v & 0x0000FF0000000000ull) >> 24) |
           ((v & 0x00FF000000000000ull) >> 40) | ((v & 0xFF00000000000000ull) >> 56);
}
static inline uint32_t bswap32(uint32_t v) {
    return (v >> 24) | ((v >> 8) & 0x0000FF00u) | ((v << 8) & 0x00FF0000u) | (v << 24);
}
#else
#define bswap64(v) (v)
#define bswap32(v) (v)
#endif

#if defined(PORT_PS3)
/* PS2 files (textures, the boot file) hold their VIF/GIF packets little-endian. `le` packets are
   converted on the way in, one field at a time: the image data itself must stay as it is. */
static inline uint64_t gs_u64(const uint64_t *q, int le) {
    return le ? bswap64(*q) : *q;
}
#else
#define gs_u64(q, le) (*(q))
#endif

/* One run of GIF data (whole quadwords). The tag state persists across runs: a DIRECT transfer may be cut in two
   by the end of a DMA block. `le`: little-endian PS2 packet read straight from a file. */
void Gs_Gif(const uint8_t *p, uint32_t qwc, int le) {
    static int tablesReady;
    static uint64_t tag_lo, tag_hi; /* current tag */
    static uint32_t loops, reg;     /* loops left, register index within the loop */
    const uint64_t *q = (const uint64_t *)p;

    static int tagFrame = -2;
    static unsigned dumped;
    if (!tablesReady) { tables_init(); tablesReady = 1; }
    if (tagFrame == -2) {
        extern int Port_Setting(const char *name, int def);
        tagFrame = Port_Setting("test_gif_tags", -1);
    }
    if ((int)sFrame != tagFrame) {
        dumped = 0;
    }
    while (qwc != 0) {
        uint32_t flg, nreg;

        sGifIters++;
        if (loops == 0) {
            sStat[3]++;
            tag_lo = gs_u64(q, le);
            tag_hi = gs_u64(q + 1, le);
            q += 2;
            qwc--;
            loops = (uint32_t)(tag_lo & 0x7FFF);
            reg = 0;
            if ((int)sFrame == tagFrame && dumped < 24) {
                uint32_t dflg = (uint32_t)((tag_lo >> 58) & 3), dnreg = (uint32_t)((tag_lo >> 60) & 15);
                fprintf(stderr, "bt3: GIFTAG frame=%u qwc=%u lo=%016llx hi=%016llx flg=%u nreg=%u loops=%u\n",
                        sFrame, qwc, (unsigned long long)tag_lo, (unsigned long long)tag_hi, dflg, dnreg, loops);
                fflush(stderr);
                dumped++;
            }
            if (loops != 0 && ((tag_lo >> 46) & 1) && ((tag_lo >> 58) & 3) == 0) {
                reg_write(0, (tag_lo >> 47) & 0x7FF);
            }
            continue;
        }
        flg = (uint32_t)((tag_lo >> 58) & 3);
        nreg = (uint32_t)(tag_lo >> 60) & 15;
        if (nreg == 0) {
            nreg = 16;
        }
        if (flg == 0) { /* PACKED: one doubleword per register */
            uint64_t value;
            sGifPacked++;
            value = gs_u64(q, le);
            uint64_t high = gs_u64(q + 1, le);
            uint32_t r = (tag_hi >> (4 * reg)) & 15;

            /* A vertex's registers have a layout of their own here, one quadword each: the vertex programs' packets and
               the models' seams are made of them (the game's other packets are REGLIST and A+D). */
            switch (r) {
            case 0x0: reg_write(0, value & 0x7FF); break;
            case 0x1: {
                uint32_t qq;
                memcpy(&qq, &gs.q, 4);
                reg_write(1, (value & 0xFF) | ((value >> 32) & 0xFF) << 8 | (high & 0xFF) << 16 | ((high >> 32) & 0xFF) << 24 | (uint64_t)qq << 32);
                break;
            }
            case 0x2: gs.st = value; { uint32_t qq = (uint32_t)high; memcpy(&gs.q, &qq, 4); } break;
            case 0x3: reg_write(3, (value & 0x3FFF) | ((value >> 32) & 0x3FFF) << 16); break;
            case 0x4: vertex(value & 0xFFFF, (value >> 32) & 0xFFFF, (uint32_t)((high >> 4) & 0xFFFFFF), !((high >> 47) & 1)); break;
            case 0x5: vertex(value & 0xFFFF, (value >> 32) & 0xFFFF, (uint32_t)high, !((high >> 47) & 1)); break;
            case 0xC: vertex(value & 0xFFFF, (value >> 32) & 0xFFFF, (uint32_t)((high >> 4) & 0xFFFFFF), 0); break;
            case 0xD: vertex(value & 0xFFFF, (value >> 32) & 0xFFFF, (uint32_t)high, 0); break;
            case 0xE: reg_write((uint32_t)(high & 0xFF), value); break;
            case 0xF: break;
            default: reg_write(r, value); break;
            }
            q += 2;
            qwc--;
            if (++reg == nreg) {
                reg = 0;
                loops--;
            }
        } else if (flg == 1) { /* REGLIST: two registers per doubleword */
            int half;
            sGifReglist++;
            for (half = 0; half < 2 && loops != 0; half++) {
                uint32_t r = (tag_hi >> (4 * reg)) & 15;
                if (r != 0xE && r != 0xF) {
                    reg_write(r, gs_u64(q + half, le));
                } else {
                    sGifNop++;
                }
                if (++reg == nreg) {
                    reg = 0;
                    loops--;
                }
            }
            q += 2;
            qwc--;
        } else { /* IMAGE: the rest of the tag's quadwords are picture data, raw */
            uint32_t n = loops < qwc ? loops : qwc;
            sGifImage++;
            sStat[6] += n;
            transfer_data((const uint8_t *)q, n * 16);
            q += 2 * n;
            qwc -= n;
            loops -= n;
        }
    }
}

/* ------------------------------------------------------------------------------------------------ VIF1 */

/* One run of VIF data (32-bit words): GIF data (DIRECT) goes to the GS, everything else to VU1 (gs_vu1.c).
   A command's data may continue in the next run (the command word often sits in the DMA tag, its data behind):
   DIRECT data is passed on as it comes, the data of the other commands is collected first. */
#if defined(PORT_PS3)
static struct { uint32_t direct, pend, need, have; } sVif;
#endif

static void vif(const uint32_t *w, uint32_t count, int le) {
#if defined(PORT_PS3)
    /* the same, but in registers while a run is read: the PPU waits some 40 cycles for what it has just stored, and that
       was several times for each of a step's 20000 codes */
    static uint32_t buf[2048];
    uint32_t direct = sVif.direct, pend = sVif.pend, need = sVif.need, have = sVif.have, codes = 0;
#else
    static uint32_t direct;                    /* quadwords of GIF data still to come */
    static uint32_t pend, need, have, buf[2048]; /* a command waiting for `need` words of data */
#endif
    uint32_t i = 0;

    while (i < count) {
        uint32_t code, cmd, num, imm;

        if (direct != 0) {
            uint32_t qwc = (count - i) / 4 < direct ? (count - i) / 4 : direct;
            if (qwc == 0) {
                break; /* misaligned run: drop it */
            }
            sStat[2] += qwc;
#if defined(PORT_PS3)
            ListPart(PART_GIF);
            sUpInList = 1;
#endif
            Gs_Gif((const uint8_t *)&w[i], qwc, le);
#if defined(PORT_PS3)
            sUpInList = 0;
            ListPart(PART_VIF);
#endif
            i += qwc * 4;
            direct -= qwc;
            continue;
        }
        if (need != 0 && have == 0 && count - i >= need && need <= 2048) {
            /* The command's data is all here, which is the usual case: used where it lies. (Copying it to `buf`
               first was a fifth of all the copying of a frame; the vertex data is copied again by the unpack.) */
            const uint32_t *b = &w[i];
            uint32_t c = (pend >> 24) & 0x7F, pn = (pend >> 16) & 0xFF;
#if defined(PORT_PS3)
            if (!GS_NO_PICTURE) { /* this and the next vectors on their way into the cache: the PPU does not read ahead */
                uint32_t k, n = count - i < need + 128 ? count - i : need + 128;

                for (k = 0; k < n; k += 32) {
                    __builtin_prefetch(b + k);
                }
            }
#endif
            if (c == 0x20) { GsVu1_SetMask(b[0]); }
            else if (c == 0x30) { GsVu1_SetRow(b); }
            else if (c == 0x31) { GsVu1_SetCol(b); }
            else if (c == 0x4A) { GsVu1_Program(pend & 0xFFFF, b, need); }
            else { GsVu1_Unpack(c, pn, pend & 0xFFFF, b); }
            i += need;
            need = 0;
            continue;
        }
        if (need != 0) {
            uint32_t n = count - i < need - have ? count - i : need - have;
            if (have + n <= 2048) {
                memcpy(&buf[have], &w[i], n * 4);
            }
            have += n;
            i += n;
            if (have == need) {
                uint32_t c = (pend >> 24) & 0x7F, pn = (pend >> 16) & 0xFF;
                if (need <= 2048) {
                    if (c == 0x20) { GsVu1_SetMask(buf[0]); }
                    else if (c == 0x30) { GsVu1_SetRow(buf); }
                    else if (c == 0x31) { GsVu1_SetCol(buf); }
                    else if (c == 0x4A) { GsVu1_Program(pend & 0xFFFF, buf, need); }
                    else { GsVu1_Unpack(c, pn, pend & 0xFFFF, buf); }
                }
                need = have = 0;
            }
            continue;
        }
        code = le ? bswap32(w[i]) : w[i];
        i++;
        cmd = (code >> 24) & 0x7F;
        num = (code >> 16) & 0xFF;
        imm = code & 0xFFFF;
#if defined(PORT_PS3)
        codes++;
#else
        sStat[1]++;
#endif
        pend = code;
        if (sDumpFrame == (int)sFrame && cmd != 0 && cmd != 0x50) {
            fprintf(stderr, "  vif %02x num %3u imm %04x\n", cmd, num, imm);
        }
        switch (cmd) {
        case 0x01: GsVu1_SetCycle(imm & 0xFF, (imm >> 8) & 0xFF); break;
        case 0x02: GsVu1_SetOffset(imm); break;
        case 0x03: GsVu1_SetBase(imm); break;
        case 0x04: GsVu1_SetItop(imm); break;
        case 0x05: GsVu1_SetMode(imm); break;
#if defined(PORT_PS3)
        case 0x14: case 0x15: case 0x17:
            ListPart(PART_VU);
            GsVu1_Call(cmd == 0x17 ? -1 : (int)imm);
            ListPart(PART_VIF);
            break;
#else
        case 0x14: case 0x15: case 0x17: { /* (BT3_DRAW_LOG: the time in vertex programs, their draws in it) */
            extern uint64_t gDrawVuNs;
            uint64_t t0 = now_ns();
            GsVu1_Call(cmd == 0x17 ? -1 : (int)imm);
            gDrawVuNs += now_ns() - t0;
            break;
        }
#endif
        case 0x20: need = 1; break;
        case 0x30: case 0x31: need = 4; break;
        case 0x4A: need = (num ? num : 256) * 2; break;
        case 0x50: case 0x51: direct = imm ? imm : 65536; break;
        default:
            if (cmd >= 0x60) {
                need = GsVu1_UnpackWords(cmd, num);
            }
            break;
        }
    }
#if defined(PORT_PS3)
    sVif.direct = direct;
    sVif.pend = pend;
    sVif.need = need;
    sVif.have = have;
    sStat[1] += codes;
#endif
}

/* ------------------------------------------------------------------------------------------------ DMA and frames */

static void screenshot(void) {
    static int every = -1;
    static uint64_t shown; /* FRAME register of the buffer that received the most pixels */
    Target *best = NULL;
    char name[64];
    FILE *fp;
    int i, x, y;

    if (every < 0) {
        every = getenv("BT3_SHOT") != NULL ? atoi(getenv("BT3_SHOT")) : 0;
    }
    {
        extern int gGsMainFbp; /* the frame's own buffer (sceGsSwapDBuff), else the one that received most pixels */
        for (i = 0; i < sTargetCount; i++) {
            if (gGsMainFbp >= 0 ? sTargets[i].fbp == (uint32_t)gGsMainFbp : (best == NULL || sTargets[i].drawn > best->drawn)) {
                best = &sTargets[i];
            }
        }
    }
    {
        static int at = -2;
        if (at == -2) {
            at = getenv("BT3_XFADE_AT") != NULL ? atoi(getenv("BT3_XFADE_AT")) : -1;
        }
        if (at >= 0 && (int)sFrame == at) {
            extern void ScrXfade_RequestCapture(void);
            extern void ScrXfade_Start(int request, uint32_t seconds); /* (the game's float, as its 32 bits) */
            ScrXfade_RequestCapture();
            ScrXfade_Start(1, 0x3F800000u);
        }
    }
    if (every > 0 && best != NULL && !sGpu && sFrame % (unsigned)every == 0 &&
        (getenv("BT3_SHOT_FROM") == NULL || (int)sFrame >= atoi(getenv("BT3_SHOT_FROM"))) &&
        (getenv("BT3_SHOT_TO") == NULL || (int)sFrame <= atoi(getenv("BT3_SHOT_TO")))) {
        uint64_t fr = (gs.frame[0] & 0x1FF) == best->fbp ? gs.frame[0] : (gs.frame[1] & 0x1FF) == best->fbp ? gs.frame[1] : shown;
        uint32_t fbw = (fr >> 16) & 0x3F, fpsm = (fr >> 24) & 0x3F;

        shown = fr;
        snprintf(name, sizeof(name), "port/build/shots/frame_%05u.ppm", sFrame);
        fp = fopen(name, "wb");
        if (fp != NULL) {
            fprintf(fp, "P6\n640 448\n255\n");
            for (y = 0; y < 448; y++) {
                for (x = 0; x < 640; x++) {
                    uint32_t c = x < (int)(fbw ? fbw : 10) * 64 ? vram_rw(best->fbp << 5, fbw ? fbw : 10, fpsm, (uint32_t)x, (uint32_t)y, 0, 0) : 0;
                    if (Gs_PsmBits(fpsm) == 16) {
                        c = (c & 31) << 3 | ((c >> 5) & 31) << 11 | ((c >> 10) & 31) << 19;
                    }
                    fwrite(&c, 1, 3, fp);
                }
            }
            fclose(fp);
        }
    }
    for (i = 0; i < sTargetCount; i++) {
        sTargets[i].drawn = 0;
    }
    if (!gPortResim) { /* (a frame that is only being re-run is not a frame of the picture; a skipped one is counted) */
        sFrame++;
    }
}

/* ---- The render thread (GPU back end only).
   On the PS2 the frame's list is executed by DMA while the CPU already runs the next frame's game logic; the game
   is built for that (two list buffers, and it waits for the previous list before sending the next one). The PC
   build does the same: the game thread hands a finished list to this thread and goes on; anything else that
   touches the GS (uploads on the GIF channel, the per-frame clear) first waits until the thread is idle, which
   is the game's own sceGsSyncPath point. The window and all drawing belong to this thread. ---- */
static pthread_t sThread;
static pthread_mutex_t sLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sWake = PTHREAD_COND_INITIALIZER, sDone = PTHREAD_COND_INITIALIZER;
static int sThreaded;
static uint64_t now_ns(void);
static int sJob;            /* 0 none, 1 start the GPU back end, 2 run a list */
static uint32_t sJobTadr;
static int sJobTte, sInitResult;
static int sStopping; /* the program is ending: the render thread leaves its loop (render_stop) */
static int sListDone; /* the list being run has been drawn and its first picture shown (Smooth motion's others may follow) */
static void run_chain(uint32_t tadr, int tte);
static void run_frozen(void);
static void walk_chain(uint32_t tadr, int tte, void (*block)(const uint32_t *tag, const uint32_t *data, uint32_t qwc, int tte));
static void freeze_block(const uint32_t *tag, const uint32_t *data, uint32_t qwc, int tte);
static size_t sFrozenUsed; /* (the copy of a frame's list for the render thread: freeze_block) */

/* BT3_GS_RACE=1 (with the render thread): finds data of a frame's list that the game changes while the list is
   being drawn. The list's blocks are hashed when the game hands the list over and again when the drawing is
   done; a block that differs is reported with its address. */
static struct { uint32_t tag, data, qwc, id; uint64_t hash; }
#if defined(PORT_PS3)
    (*sRace)[8192]; /* (made for the test, test_draw_race=1) */
#else
    sRace[2][8192];
#endif
static uint32_t sRaceCount[2];

static void race_walk(uint32_t tadr, int which) {
    uint32_t stack[2], sp = 0, n = 0;
    int guard;

    for (guard = 0; guard < 8192; guard++) {
        const uint32_t *tag = (const uint32_t *)gs_dma_ptr(tadr), *data;
        uint32_t qwc = tag[0] & 0xFFFF, id = (tag[0] >> 28) & 7, addr = tag[1], i;
        uint64_t h = 1469598103934665603ull;
        int end = 0;

        switch (id) {
        case 0: data = (const uint32_t *)gs_dma_ptr(addr); end = 1; break;
        case 1: data = tag + 4; tadr += 16 + qwc * 16; break;
        case 2: data = tag + 4; tadr = addr; break;
        case 3: case 4: data = (const uint32_t *)gs_dma_ptr(addr); tadr += 16; break;
        case 5: data = tag + 4; if (sp < 2) { stack[sp++] = tadr + 16 + qwc * 16; } tadr = addr; break;
        case 6: data = tag + 4; if (sp > 0) { tadr = stack[--sp]; } else { end = 1; } break;
        default: data = tag + 4; end = 1; break;
        }
        for (i = 0; i < 4; i++) {
            h = (h ^ tag[i]) * 1099511628211ull;
        }
        for (i = 0; i < qwc * 4; i++) {
            h = (h ^ data[i]) * 1099511628211ull;
        }
        sRace[which][n].tag = Port_Addr(tag);
        sRace[which][n].data = Port_Addr(data);
        sRace[which][n].qwc = qwc;
        sRace[which][n].id = id;
        sRace[which][n].hash = h;
        n++;
        if (end) {
            break;
        }
    }
    sRaceCount[which] = n;
}

static void race_compare(void) {
    uint32_t i, shown = 0;
    if (sRaceCount[0] != sRaceCount[1]) {
        fprintf(stderr, "race: frame %u: the list had %u blocks when handed over and %u after drawing\n", sFrame, sRaceCount[0], sRaceCount[1]);
    }
    for (i = 0; i < sRaceCount[0] && i < sRaceCount[1] && shown < 6; i++) {
        if (sRace[0][i].hash != sRace[1][i].hash || sRace[0][i].tag != sRace[1][i].tag) {
            fprintf(stderr, "race: frame %u: block %u of %u changed while drawn: tag at %08x id %u, %u quadwords of data at %08x\n", sFrame, i,
                    sRaceCount[0], sRace[0][i].tag, sRace[0][i].id, sRace[0][i].qwc, sRace[0][i].data);
            shown++;
        }
    }
}

static void *render_thread(void *arg) {
    extern void PortInput_Pump(void); /* gs_input.c */
    (void)arg;
    pthread_mutex_lock(&sLock);
    for (;;) {
        while (sJob == 0 && !sStopping) {
            /* waiting for the game's next list: the window's events every millisecond (the window is this thread's) */
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_nsec += 1000000;
            if (until.tv_nsec >= 1000000000) {
                until.tv_nsec -= 1000000000;
                until.tv_sec++;
            }
            if (pthread_cond_timedwait(&sWake, &sLock, &until) != 0 && sJob == 0 && !sStopping && sGpu) {
                pthread_mutex_unlock(&sLock);
                PortInput_Pump();
                pthread_mutex_lock(&sLock);
            }
        }
        if (sStopping && sJob == 0) {
            pthread_mutex_unlock(&sLock);
            return NULL;
        }
        if (sJob == 1) {
            sInitResult = GsGpu_Init();
        } else {
            uint32_t tadr = sJobTadr;
            int tte = sJobTte;
            pthread_mutex_unlock(&sLock);
            {
                extern void GsGpu_InterpHurry(int on);
                GsGpu_InterpHurry(0);
            }
            run_frozen();
            pthread_mutex_lock(&sLock);
            sListDone = 1;
            pthread_cond_broadcast(&sDone);
            pthread_mutex_unlock(&sLock);
            {
                extern void GsGpu_InterpRun(void); /* gs_draw.c: Smooth motion's pictures after the first, each when due */
                if (sGpu) {
                    GsGpu_InterpRun();
                }
            }
            if (getenv("BT3_GS_RACE") != NULL) {
                race_walk(tadr, 1);
                race_compare();
            }
            pthread_mutex_lock(&sLock);
        }
        sJob = 0;
        pthread_cond_broadcast(&sDone);
    }
    return NULL;
}

#if defined(PORT_PS3)
/* ---- The drawing's thread (setting "draw_thread"; the thread itself: port/ps3/ps3draw.c). The PS2's VIF read a list
   while the game computed its next step, and the game is made for that: it writes its lists in two buffers in turn,
   and waits (sceGsSyncPath, its DMA waits) before it changes or gives back what a list on its way refers to. Here the
   list handed over last is on its way until the thread is done with it: the game waits for that at those same places
   (Gs_RenderIdle), before it does anything else with the GS, and before memory the list refers to is given back or read
   into (Port_DrawTouch). There is never a second list waiting. ---- */
#include "../../ps3/ps3draw.h"
static uint32_t sListTadr;
static int sListTte;
static uint64_t sListNs;                       /* what the last list took to draw */
static uint64_t sBlockedNs;                    /* what the game has waited for one, since it handed the last over */
static uint32_t sListPages[0x40000000 >> 17];  /* a bit for each 4 KB of the game's memory a list refers to */
static int sRaceOut;                           /* a list is out, to be compared (test_draw_race) */

/* Nothing is being drawn: a race the test looks for has happened by now. */
static void race_check(void) {
    if (sRaceOut) {
        sRaceOut = 0;
        race_walk(sListTadr, 1);
        race_compare();
    }
}

static void render_wait(void) {
    if (Port_DrawBusy()) {
        uint64_t t = now_ns();

        Port_DrawWait();
        sBlockedNs += now_ns() - t;
    }
    race_check();
}

void Gs_RenderIdle(void) {
    if (!Port_OnDrawThread()) {
        render_wait();
    }
}

int Gs_RenderThreaded(void) { return sThreaded; }

/* The program ends (atexit): the list being drawn first. */
static void render_stop(void) { Gs_RenderIdle(); }

/* The game is about to write over `size` bytes at `addr` (Port_Addr's), or gives them back: not while they are being
   drawn. */
void Port_DrawTouch(uint32_t addr, uint32_t size) {
    uint32_t page, last = (addr + size - 1) >> 12;

    if (size == 0 || (!Port_DrawBusy() && !sRaceOut)) {
        return;
    }
    for (page = addr >> 12; page <= last; page++) {
        if (page >= 0x40000 || (sListPages[page >> 5] >> (page & 31) & 1)) {
            Gs_RenderIdle();
            return;
        }
    }
}

static void note_pages(const uint32_t *tag, const uint32_t *data, uint32_t qwc, int tte) {
    uint32_t page = Port_Addr(data) >> 12, last = (Port_Addr(data) + qwc * 16 - 1) >> 12;

    (void)tte;
    for (; qwc != 0 && data != tag + 4 && page <= last && page < 0x40000; page++) {
        sListPages[page >> 5] |= 1u << (page & 31);
    }
}
#else
/* Blocks until the render thread has nothing to do. */
static void render_wait(void) {
    pthread_mutex_lock(&sLock);
    while (sJob != 0) {
        pthread_cond_wait(&sDone, &sLock);
    }
    pthread_mutex_unlock(&sLock);
}

/* At the program's end (atexit), from the game's thread: the list being drawn is finished, then the thread leaves
   its loop and is waited for, so that nothing it uses (the window, the device) is taken down under it. From the
   render thread itself (Esc in the window, the settings window's Quit) there is nothing to wait for. */
static void render_stop(void) {
    if (!sThreaded || pthread_equal(pthread_self(), sThread)) {
        return;
    }
    render_wait();
    pthread_mutex_lock(&sLock);
    sStopping = 1;
    pthread_cond_broadcast(&sWake);
    pthread_mutex_unlock(&sLock);
    pthread_join(sThread, NULL);
}

/* For the pad read (plat_stub.c), when the game has time to spare: returns once the list handed over last has been
   drawn and its first picture shown. Without the thread that drawing comes before the pads are read, at the start of
   the next tick; with it the game read the pads at once and the drawing went on beside it, which made what was read
   older by the drawing's time when its picture came (2.4 ms measured at 2x). A game that is behind does not wait
   here: then the drawing beside the game's work is what the thread is for. */
void Gs_RenderListWait(void) {
    if (!sThreaded || pthread_equal(pthread_self(), sThread)) {
        return;
    }
    pthread_mutex_lock(&sLock);
    while (sJob == 2 && !sListDone) {
        pthread_cond_wait(&sDone, &sLock);
    }
    pthread_mutex_unlock(&sLock);
}

int Gs_RenderThreaded(void) {
    return sThreaded;
}

int Gs_OnRenderThread(void) {
    return sThreaded && pthread_equal(pthread_self(), sThread);
}

/* For the game's thread before it touches what the render thread uses while it runs a list (GS memory and registers,
   the back end): returns once the thread has nothing to do. Without the thread, at once. */
void Gs_RenderIdle(void) {
    if (sThreaded && !pthread_equal(pthread_self(), sThread)) { /* (on the render thread itself: it is the one running) */
        render_wait();
    }
}

static void render_post(int job, uint32_t tadr, int tte) {
    pthread_mutex_lock(&sLock);
    sJob = job;
    sListDone = 0;
    sJobTadr = tadr;
    sJobTte = tte;
    pthread_cond_signal(&sWake);
    pthread_mutex_unlock(&sLock);
}
#endif

static uint64_t now_ns(void) {
#if defined(PORT_PS3)
    /* The profiling clock: the processor's timebase (mftb). The frequency comes from LV2
       directly: calibrating against sysGetSystemTime at startup gave a rate that was several
       times off whenever the emulator fast-forwarded before the first vertical blank. */
    static uint64_t ticksPerSec, base;
    uint32_t hi, lo;
    uint64_t tb;

    __asm__ __volatile__("mftbu %0; mftb %1" : "=r"(hi), "=r"(lo));
    tb = ((uint64_t)hi << 32) | lo;
    if (ticksPerSec == 0) {
        ticksPerSec = sysGetTimebaseFrequency();
        base = tb;
        if (ticksPerSec == 0) {
            ticksPerSec = 79800000ull;
        }
    }
    tb -= base; /* (in two parts: all the ticks by 10^9 pass 64 bits after 231 seconds) */
    return tb / ticksPerSec * 1000000000ull + tb % ticksPerSec * 1000000000ull / ticksPerSec;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

/* getenv for the renderer's files (gs_internal.h): remembered per name. The names are string literals, so the
   same call site always passes the same pointer and the search is a few pointer comparisons. */
#undef getenv
const char *Port_GetEnv(const char *name) {
#if defined(PORT_PS3)
    (void)name;
    return NULL;
#else
    static struct { const char *name, *value; } known[256];
    static volatile int count;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    const char *value;
    int i, n = count;

    for (i = 0; i < n; i++) {
        if (known[i].name == name) {
            return known[i].value;
        }
    }
    value = getenv(name);
    pthread_mutex_lock(&lock);
    if (count < 256) {
        known[count].name = name;
        known[count].value = value;
        count++; /* published last: a reader never sees a half-written entry */
    }
    pthread_mutex_unlock(&lock);
    return value;
#endif
}
/* Each place a variable is asked for remembers its answer (the names are literals; the environment does not
   change while the game runs). Asked in the middle of drawing, the search in Port_GetEnv was 3% of a frame. */
#define getenv(name) (__extension__({ static const char *v_; static int k_; if (!k_) { v_ = Port_GetEnv(name); k_ = 1; } v_; }))

/* Which renderer: BT3_GS = "gpu" (the window), "1" (the software reference), "none" (nothing is drawn: tests).
   Without the variable a release program opens its window, so that it can be started by a double click; a
   developer's build draws nothing, as the checks expect. */
static const char *gs_mode(void) {
    extern volatile uint32_t gPortDataStripped; /* plat_mem.c: 1 in a release program */
    const char *m = getenv("BT3_GS");

    if (m == NULL) {
        return gPortDataStripped == 1 ? "gpu" : NULL;
    }
    return strcmp(m, "none") == 0 || strcmp(m, "off") == 0 || strcmp(m, "0") == 0 ? NULL : m;
}

static int render_thread_wanted(void) {
    extern int Port_Setting(const char *name, int def);
    extern int SDL_GetNumLogicalCPUCores(void);
    const char *e = getenv("BT3_GS_THREAD");
    int want = e != NULL ? atoi(e) != 0 : Port_Setting("render_thread", 0) != 0;
#ifdef __APPLE__
    want = 0;
#endif
    if (want && e == NULL && (Port_Setting("gpu_api", 0) == 1 || SDL_GetNumLogicalCPUCores() <= 2)) {
        want = 0;
    }
    return want;
}

static int gs_on(void) {
#if defined(PORT_PS3)
    return 1;
#else
    static int on = -1;

    if (on < 0) {
        on = gs_mode() != NULL;
        tables_init();
        gs.prmodecont = 1; /* the GS starts with the attributes in PRIM */
        sDrawFrom = getenv("BT3_GS_FROM") != NULL ? atoi(getenv("BT3_GS_FROM")) : 0;
        sDumpFrame = getenv("BT3_GS_DUMP") != NULL ? atoi(getenv("BT3_GS_DUMP")) : -1;
        if (getenv("BT3_GS_PROBE") != NULL) {
            sscanf(getenv("BT3_GS_PROBE"), "%d,%d", &sProbeX, &sProbeY);
        }
        if (on && strcmp(gs_mode(), "gpu") == 0) {
            /* The render thread (setting "render_thread", F1 > Video; BT3_GS_THREAD=0/1 over it): the back end, the
               window and the list run on a thread of their own while the game computes the next tick. Not with
               OpenGL (its context is one thread's, and the game's thread asks the back end for a few things), not
               on macOS (a window there is the main thread's), not with two logical processors or fewer. */
            sThreaded = render_thread_wanted();
            if (sThreaded) {
                pthread_create(&sThread, NULL, render_thread, NULL);
                render_post(1, 0, 0);
                render_wait();
                sGpu = sInitResult;
                atexit(render_stop);
                if (sGpu && GsGpu_BackendIsGl()) {
                    fprintf(stderr, "bt3: render thread: the Vulkan renderer did not start; OpenGL on the thread (the game's own reads of the picture are left out)\n");
                }
            } else {
                sGpu = GsGpu_Init();
            }
        }
    }
    return on;
#endif
}

/* A transfer on the GIF channel itself (the game uses it for texture uploads outside the frame's list):
   `qwc` quadwords of GIF data at `addr`, or with chain = 1 a source chain of them starting at `addr`. */
void Port_GsGifChannel(uint32_t addr, uint32_t qwc, int chain) {
    int guard;

    if (!gs_on()) {
        return;
    }
    if (sThreaded) {
        render_wait(); /* the GS is one device: this transfer goes after the list that is being drawn */
    }
#if defined(PORT_PS3)
    race_check();
    sMenuMode = gPortMenuMode;
#endif
    if (!chain) {
        Gs_Gif((const uint8_t *)gs_dma_ptr(addr), qwc, 0);
        return;
    }
    for (guard = 0; guard < 100000; guard++) {
        const uint32_t *tag = (const uint32_t *)gs_dma_ptr(addr);
        uint64_t t = *(const uint64_t *)tag; /* one 64-bit store by the builder: native order on both hosts */
        uint32_t n = (uint32_t)(t & 0xFFFF), id = (uint32_t)((t >> 28) & 7), ref = (uint32_t)(t >> 32);

        if (id == 0 || id == 3 || id == 4) {
            Gs_Gif((const uint8_t *)gs_dma_ptr(ref), n, 0);
            addr += 16;
        } else {
            Gs_Gif((const uint8_t *)(tag + 4), n, 0);
            addr = id == 2 ? ref : addr + 16 + n * 16;
        }
        if (id == 0 || id == 7) {
            break;
        }
    }
}

#if defined(PORT_PS3)
/* The list handed over last, on the thread that draws. */
static void list_run(void) {
    extern int gRsx3dPair; /* port/ps3/gs_rsx3d.c */
    uint64_t t = now_ns();
    int skipped = gsSkipFrame;

    ListPart(PART_VIF);
    run_chain(sListTadr, sListTte);
    if (gRsx3dPair == 2) {
        run_chain(sListTadr, sListTte);
    }
    sListNs = now_ns() - t;
    Port_DiagList(skipped);
}
#endif

/* Carries out a source-chain transfer on VIF1 that starts at `tadr` (PS2 address = host address). */
void Port_GsVif1Chain(uint32_t tadr, int tte) {
    static uint64_t next, start, sum, worst, sumGame, sumList, sumTex, sumPipe, sumEnd, perMin = ~0ull, perMax;
    static unsigned n, over;
    static int sPerfLog = -1; /* test_fps_log: the once-a-second work split too (a console run cannot set BT3_GS_VERBOSE) */
    uint64_t t, tChain;

    if (!gs_on()) {
        return;
    }
    if (sPerfLog < 0) {
        extern int Port_Setting(const char *name, int def);
        sPerfLog = Port_Setting("test_fps_log", 0) != 0;
    }
#if defined(PORT_PS3)
    {   /* the RSX's frames too */
#else
    if (!sGpu) {
#endif
#if defined(PORT_PS3)
        {   /* the console's split: the display list (the GS emulation), the game's own blanks, and the rest
               (its menu code and the present). One chain is one presented frame here. */
            static uint64_t prevStart, sumList, sumHeld, sumSlept, sumRest, minGap = ~0ull, maxGap;
            static unsigned count;
            extern int Port_Setting(const char *name, int def);
            static int tried;
            extern unsigned long long gPortSleptNs;
            uint64_t e0, slept, list, held, gap, rest;

            static int sDrawEvery = -1; /* test_draw_every=N: only one list in N is drawn, to test the logic quickly */
            static unsigned sLists;

            if (!tried) {
                tried = 1;
                sDrawEvery = Port_Setting("test_draw_every", 1);
                sRace = Port_Setting("test_draw_race", 0) != 0 ? malloc(2 * sizeof(*sRace)) : NULL;
                sThreaded = sSeamHold = Port_Setting("draw_thread", 1) != 0 && Port_DrawStart(list_run);
                atexit(render_stop);
            }
            render_wait(); /* the list before this one: the PS2's sceGsSyncPath */
            e0 = now_ns();
            slept = (uint64_t)gPortSleptNs;
            gPortSleptNs = 0;
            /* what passed since the last list was handed over has that one's time in it, not this one's */
            list = sListNs;
            held = sThreaded ? sBlockedNs : list;
            sBlockedNs = sListNs = 0;
            sListTadr = tadr;
            sListTte = tte;
            sMenuMode = gPortMenuMode;
            seam_give();
            if (sThreaded || sRace != NULL) {
                memset(sListPages, 0, sizeof(sListPages));
                walk_chain(tadr, tte, note_pages);
            }
            if (sRace != NULL) {
                race_walk(tadr, 0);
                sRaceOut = 1;
            }
            gap = prevStart != 0 ? e0 - prevStart : 0;
            prevStart = e0;
            rest = gap > held + slept ? gap - held - slept : 0;
            sumList += list;
            sumHeld += held;
            sumSlept += slept;
            sumRest += rest;
            {
                extern void Port_DiagFrame(unsigned long long listNs, unsigned long long heldNs, unsigned long long sleptNs, unsigned long long restNs);
                Port_DiagFrame(list, held, slept, rest); /* ps3diag.c */
            }
            if (gap != 0) {
                if (gap < minGap) { minGap = gap; }
                if (gap > maxGap) { maxGap = gap; }
            }
            if (++count == 60) {
                if (sPerfLog) {
                    fprintf(stderr, "time: ps3 frame: %.1f ms = list %.1f + sleep %.1f + rest %.1f (last 60, %.1f..%.1f); drawing it %.1f\n",
                            (double)(sumHeld + sumSlept + sumRest) / 60e6, (double)sumHeld / 60e6, (double)sumSlept / 60e6,
                            (double)sumRest / 60e6, (double)minGap / 1e6, (double)maxGap / 1e6, (double)sumList / 60e6);
                    fflush(stderr);
                }
                count = 0;
                sumList = sumHeld = sumSlept = sumRest = 0;
                minGap = ~0ull;
                maxGap = 0;
            }
            if (sDrawEvery <= 1 || sLists++ % (unsigned)sDrawEvery == 0) {
                if (sThreaded) {
                    Port_DrawPost();
                } else {
                    list_run();
                }
            }
        }
#else
        run_chain(tadr, tte);
#endif
#if defined(PORT_PS3)
        if (sFrame <= 1) { fprintf(stderr, "bt3: VIF1 run_chain returned\n"); fflush(stderr); }
#endif
        return;
    }
    tChain = now_ns();
    if (sThreaded) {
        extern void GsGpu_InterpHurry(int on); /* gs_draw.c: the next list is here: the tick's real picture at once */
        GsGpu_InterpHurry(1);
        render_wait(); /* the previous list must be finished before this one starts (the PS2's sceGsSyncPath) */
    } else {
        run_chain(tadr, tte);
    }
    /* The frame's work ends here. Time it (BT3_GS_VERBOSE), then keep 30 frames per second. */
    t = now_ns();
    if (start != 0) {
        extern unsigned long long gPortSleptNs;
        uint64_t waited = (uint64_t)gPortSleptNs;
        uint64_t work = t - start > waited ? t - start - waited : 0; /* without the waiting for the vertical blank */
        gPortSleptNs = 0;
        {   /* a frame over budget: where the time went and what was created in it (in an online match a frame of
               100 ms or more always, without BT3_GS_VERBOSE: the other player's copy waits for this one meanwhile;
               the time this copy itself waited for the other player is said apart, gs/net.c) */
            extern unsigned gGpuNewTex, gGpuNewTexPixels, gGpuNewPipes;
            extern uint64_t gGpuTexNs, gGpuPipeNs, gGpuEndNs, gPortNetWaitNs;
            extern int Port_NetActive(void);
            uint64_t netWait = gPortNetWaitNs;
            gPortNetWaitNs = 0;
            if (work > 33366700ull && (getenv("BT3_GS_VERBOSE") != NULL || (Port_NetActive() && work - (netWait < work ? netWait : work) >= 100000000ull))) {
                fprintf(stderr, "slow: frame %u: %.1f ms = game %.1f ms (of it waiting for the other player %.1f ms) + display list %.1f ms; "
                                "%u new textures (%u pixels), %u new pipelines\n",
                        sFrame, (double)work / 1e6, (double)(tChain - start) / 1e6, (double)netWait / 1e6, (double)(t - tChain) / 1e6, gGpuNewTex,
                        gGpuNewTexPixels, gGpuNewPipes);
                fprintf(stderr, "slow:   of the display list time: texture decoding %.1f ms, pipeline creation %.1f ms, submitting the frame %.1f ms\n",
                        (double)gGpuTexNs / 1e6, (double)gGpuPipeNs / 1e6, (double)gGpuEndNs / 1e6);
            }
            /* per second: where the work goes (the game's own code, walking the list, and of that the GPU side) */
            sumGame += tChain - start > waited ? tChain - start - waited : 0;
            sumList += t - tChain;
            sumTex += gGpuTexNs;
            sumPipe += gGpuPipeNs;
            sumEnd += gGpuEndNs;
            gGpuNewTex = gGpuNewTexPixels = gGpuNewPipes = 0;
            gGpuTexNs = gGpuPipeNs = gGpuEndNs = 0;
        }
        if (getenv("BT3_BURN_MS") != NULL) { /* testing: a slower machine, by burning time in every frame */
            uint64_t until = now_ns() + (uint64_t)atoi(getenv("BT3_BURN_MS")) * 1000000ull;
            while (now_ns() < until) {
            }
        }
        sum += work;
        if (work > worst) { worst = work; }
        if (work > 33366700ull) { over++; }
        if (++n == 60) {
            if (getenv("BT3_GS_VERBOSE") != NULL || sPerfLog) {
                fprintf(stderr, "time: frame %u: work per frame: average %.1f ms, worst %.1f ms, %u of 60 over the 33.4 ms budget\n",
                        sFrame, (double)sum / 60e6, (double)worst / 1e6, over);
                fprintf(stderr, "time:   of the average: game code %.1f ms, display list %.1f ms (of which: texture decoding %.1f, "
                                "pipeline creation %.1f, ending and submitting the frame %.1f)\n",
                        (double)sumGame / 60e6, (double)sumList / 60e6, (double)sumTex / 60e6, (double)sumPipe / 60e6, (double)sumEnd / 60e6);
            }
            if (getenv("BT3_GS_VERBOSE") != NULL || sPerfLog) {
                fprintf(stderr, "time:   frames lasted %.1f to %.1f ms (33.4 in a fight, 16.7 in the menus)\n", (double)perMin / 1e6, (double)perMax / 1e6);
            }
            n = 0; sum = 0; worst = 0; over = 0;
            sumGame = sumList = sumTex = sumPipe = sumEnd = 0;
            perMin = ~0ull;
            perMax = 0;
        }
    }
    /* pacing is done at the vertical blank (Port_VBlank in plat_stub.c): 60 per second, the game waits for one
       per menu frame and two per battle frame */
    (void)next;
    t = now_ns();
    if (start != 0) { /* the frame from start to start, waiting included */
        if (t - start < perMin) { perMin = t - start; }
        if (t - start > perMax) { perMax = t - start; }
    }
    start = t;
    if (sThreaded) {
        if (getenv("BT3_GS_RACE") != NULL) {
            race_walk(tadr, 0);
        }
        sFrozenUsed = 0;
        walk_chain(tadr, tte, freeze_block);
        render_post(2, tadr, tte);
    }
}

/* One block of a frame's list into VIF1: its tag's last two words (with TTE) and its data.
   A REF block marked by Dma_AddRefLe() holds a little-endian PS2 packet (a texture upload straight from a
   file), so the VIF codes and the GIF fields are converted on the way in. */
#define GS_REF_LE_MARKER 0x4C454946u /* 'LEIF', matches DMA_REF_LE_MARKER in include/sys/dma.h */
static void chain_block(const uint32_t *tag, const uint32_t *data, uint32_t qwc, int tte) {
    /* Runtime-built packets are host-endian (big-endian on PS3): their u64 fields are stored
       numerically and must not be swapped. Only REF blocks marked Dma_AddRefLe() come straight
       from a little-endian PS2 file. */
    int le = tag[2] == GS_REF_LE_MARKER;
    sStat[0]++;
#if defined(PORT_PS3)
    if (sFrame == 0 && sStat[0] <= 8) { fprintf(stderr, "bt3: VIF block[%u] begin qwc=%u tte=%d le=%d\n", sStat[0], qwc, tte, le); fflush(stderr); }
#endif
#if defined(PORT_PS3)
    if (((tag[0] >> 28) & 7) == 6 && tte && !le && sVif.direct == 0 && sVif.need == 0) { /* RET: what a model's CALL led to */
        int was = ListPart(PART_VU), drawn = GsVu1_Mesh(tag + 2, 2 + qwc * 4);

        ListPart(was);
        if (drawn) {
            return;
        }
    }
#endif
    if (tte && !le) {
        vif(tag + 2, 2, 0);
    }
#if defined(PORT_PS3)
    if (sFrame == 0 && sStat[0] <= 8) { fprintf(stderr, "bt3: VIF block[%u] data\n", sStat[0]); fflush(stderr); }
#endif
    vif(data, qwc * 4, le);
#if defined(PORT_PS3)
    if (sFrame == 0 && sStat[0] <= 8) { fprintf(stderr, "bt3: VIF block[%u] done\n", sStat[0]); fflush(stderr); }
#endif
}

static void chain_end(void);

/* With the render thread: the frame's list as it was when the game handed it over. The game goes on with the next
   frame meanwhile and writes over data the list refers to (BT3_GS_RACE found the block of the view the fighters
   are drawn with: a jumping camera), so every block the list takes, its tag included, is copied on the game's
   thread at the hand-over, and the render thread works from the copy: what it sees is what the list was at that
   moment, as without the thread. Each block in sFrozen: qwc, tte, the tag's four words, then the data. */
static uint32_t *sFrozen;
static size_t sFrozenSize;

static void freeze_block(const uint32_t *tag, const uint32_t *data, uint32_t qwc, int tte) {
    size_t need = 6 + (size_t)qwc * 4;
    uint32_t *o;

    if (sFrozenUsed + need > sFrozenSize) {
        size_t size = sFrozenSize ? sFrozenSize * 2 : (size_t)1 << 20;
        while (size < sFrozenUsed + need) {
            size *= 2;
        }
        sFrozen = realloc(sFrozen, size * sizeof(uint32_t));
        sFrozenSize = size;
    }
    o = sFrozen + sFrozenUsed;
    o[0] = qwc;
    o[1] = (uint32_t)tte;
    memcpy(o + 2, tag, 16);
    memcpy(o + 6, data, (size_t)qwc * 16);
    sFrozenUsed += need;
}

static void run_frozen(void) {
    size_t at = 0;
    extern void GsGpu_ListStart(void); /* gs_draw.c: BT3_DRAW_LOG times a picture from here */

#if defined(PORT_PS3)
    sMenuFreeNow = 0;
#endif
    gs2d_frame_begin();
    GsGpu_ListStart();
    while (at < sFrozenUsed) {
        const uint32_t *b = sFrozen + at;
        chain_block(b + 2, b + 6, b[0], (int)b[1]);
        at += 6 + (size_t)b[0] * 4;
    }
    chain_end();
}

/* Walks one frame's list, the DMA chain at `tadr` on VIF1, handing each block to `block`. */
static void walk_chain(uint32_t tadr, int tte, void (*block)(const uint32_t *tag, const uint32_t *data, uint32_t qwc, int tte)) {
    uint32_t stack[2], sp = 0;
    int guard;

    for (guard = 0; guard < 100000; guard++) {
        const uint32_t *tag = (const uint32_t *)gs_dma_ptr(tadr);
#if defined(PORT_PS3)
        /* a broken list: name the tags that led here instead of dying on the read */
        static uint32_t hist[16][5];
        if ((tadr & 15) != 0 || (uint32_t)(uintptr_t)tag >= 0x40000000u) {
            int h;
            for (h = guard > 16 ? guard - 16 : 0; h < guard; h++) {
                const uint32_t *t = hist[h & 15];
                fprintf(stderr, "bt3: broken chain: tag[%d] at %08x: %08x %08x %08x %08x\n", h, t[0], t[1], t[2], t[3], t[4]);
            }
            fprintf(stderr, "bt3: broken chain: next tag at %08x, frame %u\n", tadr, sFrame);
            fflush(stderr);
            break;
        }
        hist[guard & 15][0] = tadr;
        memcpy(&hist[guard & 15][1], tag, 16);
#endif
        uint32_t qwc = tag[0] & 0xFFFF, id = (tag[0] >> 28) & 7, addr = tag[1]; /* a game address: all 32 bits */
        const uint32_t *data;
        int end = 0;

        switch (id) {
        case 0: data = (const uint32_t *)gs_dma_ptr(addr); end = 1; break;                 /* REFE */
        case 1: data = tag + 4; tadr += 16 + qwc * 16; break;                             /* CNT */
        case 2: data = tag + 4; tadr = addr; break;                                       /* NEXT */
        case 3: case 4: data = (const uint32_t *)gs_dma_ptr(addr); tadr += 16; break;      /* REF, REFS */
        case 5: data = tag + 4; if (sp < 2) { stack[sp++] = tadr + 16 + qwc * 16; } tadr = addr; break; /* CALL */
        case 6: data = tag + 4; if (sp > 0) { tadr = stack[--sp]; } else { end = 1; } break;          /* RET */
        default: data = tag + 4; end = 1; break;                                          /* END */
        }
        if (sDumpFrame == (int)sFrame) {
            fprintf(stderr, "  dma tag at %08x: id %u qwc %u addr %08x | %08x %08x (depth %u)\n", (unsigned)Port_Addr(tag), id, qwc, addr, tag[2], tag[3], sp);
        }
#if defined(PORT_PS3)
        if (sFrame == 0 && guard < 8) {
            fprintf(stderr, "bt3: chain tag[%d] id=%u qwc=%u addr=%08x tte=%d\n", guard, id, qwc, addr, tte); fflush(stderr);
        }
#endif
        block(tag, data, qwc, tte);
#if defined(PORT_PS3)
        if (sFrame == 0 && guard < 8) { fprintf(stderr, "bt3: chain block[%d] returned\n", guard); fflush(stderr); }
#endif
        if (end) {
#if defined(PORT_PS3)
            if (sFrame == 0) { fprintf(stderr, "bt3: walk_chain terminating at tag[%d]\n", guard); fflush(stderr); }
#endif
            break;
        }
    }
#if defined(PORT_PS3)
    if (guard == 100000) { fprintf(stderr, "bt3: chain guard exhausted\n"); fflush(stderr); }
    if (sFrame == 0) { fprintf(stderr, "bt3: walk_chain exit\n"); fflush(stderr); }
#endif
}

/* Executes one frame's list: the DMA chain at `tadr` on VIF1, then the end-of-frame work of the back end. */
static void run_chain(uint32_t tadr, int tte) {
    extern void GsGpu_ListStart(void);
#if defined(PORT_PS3)
    uint64_t t0 = now_ns();
    {
        static int dumpSet;
        if (!dumpSet) {
            extern int Port_Setting(const char *name, int def);
            dumpSet = 1;
            sDumpFrame = Port_Setting("test_gs_dump", -1);
        }
    }
    {
        static int once;
        if (!once) {
            once = 1;
            fprintf(stderr, "bt3: BUILD menu8v14 off8bad=%d\n", sOff8Bad);
            fflush(stderr);
        }
    }
    /* test_gs_skip=N: draw and present only every Nth frame, so that menus can be walked through in tests at
       N times the speed (the software rasteriser is the slow part of the PS3 build). Game state is untouched:
       the GS is only a picture device here, and the game never reads the picture back. */
    {
        static unsigned skipCount;
        static int skip = -1;

        if (skip < 0) {
            extern int Port_Setting(const char *name, int def);
            skip = Port_Setting("test_gs_skip", 1);
            if (skip < 1) {
                skip = 1;
            }
        }
        if (skip > 1 && (skipCount++ % (unsigned)skip) != 0) {
            return;
        }
    }
#endif

    {
        static int trace = -1;

        if (trace < 0) {
            extern int Port_Setting(const char *name, int def);

            trace = Port_Setting("test_video_trace", 0) != 0;
        }
        if (trace && sFrame <= 200) {
            fprintf(stderr, "bt3: chain begin frame=%u\n", sFrame);
            fflush(stderr);
        }
    }
    gs2d_frame_begin();
#if defined(PORT_PS3)
    {
        uint64_t tb = now_ns();
        sProfBeginNs = tb - t0;
        GsGpu_ListStart();
        sProfGpuListNs = now_ns() - tb;
        sProfWalkCalls++;
    }
#else
    GsGpu_ListStart();
#endif
    walk_chain(tadr, tte, chain_block);
#if defined(PORT_PS3)
    {
        uint64_t t1 = now_ns();
        if (sFrame == 0) { fprintf(stderr, "bt3: run_chain before chain_end\n"); fflush(stderr); }
        sProfWalkNs = t1 - t0;
        chain_end();
    }
#else
    chain_end();
#endif
#if defined(PORT_PS3)
    if (sFrame <= 1) { fprintf(stderr, "bt3: run_chain after chain_end\n"); fflush(stderr); }
#endif
}

#if defined(PORT_PS3)
static double part_ms(int part) { /* of the list that ends (without what it calls, unlike the others) */
    return (double)gListPart[part] * 1e3 / (double)sysGetTimebaseFrequency();
}
#endif

static void chain_end(void) {
#if defined(PORT_PS3)
    extern void Port_StageTrace(const char *what);
    {
        static uint64_t last, lastSys;
        uint64_t t = now_ns();
        uint64_t ts = (uint64_t)sysGetSystemTime();
        double dtms = last != 0 ? (double)(t - last) / 1e6 : 0.0;

        if (perf_log_on() && ((sFrame % 10) == 0 || dtms > 18.0)) {
            fprintf(stderr, "bt3: FRAMETIME frame=%u dt=%.1fms sysdt=%.1fms\n", sFrame,
                    dtms,
                    lastSys != 0 ? (double)(ts - lastSys) / 1e3 : 0.0);
            fflush(stderr);
        }
        last = t;
        lastSys = ts;
    }
    if (sFrame == 0) { Port_StageTrace("chain_end: enter"); Port_StageTrace("chain_end: before verbose getenv"); }
#endif
    {
        const char *verbose = getenv("BT3_GS_VERBOSE");
#if defined(PORT_PS3)
        if (sFrame == 0) { Port_StageTrace("chain_end: after verbose getenv"); }
#endif
        if (verbose != NULL && (sFrame < 4 || sFrame % 60 == 0)) {
            fprintf(stderr, "gs: frame %u: %u DMA tags, %u VIF codes, %u DIRECT qwords, %u GIF tags, %u register writes, %u vertices, "
                            "%u image qwords, %d targets\n", sFrame, sStat[0], sStat[1], sStat[2], sStat[3], sStat[4], sStat[5],
                    sStat[6], sTargetCount);
        }
    }
#if defined(PORT_PS3)
    if (sFrame == 0) { Port_StageTrace("chain_end: before dump check"); }
#endif
    if (sDumpFrame == (int)sFrame) {
        static const int pt[5][2] = {{360, 330}, {362, 331}, {100, 100}, {400, 250}, {364, 300}};
        int k;
        for (k = 0; k < 5; k++) {
            fprintf(stderr, "  end of frame at (%d,%d): frame %08x, depth memory %08x\n", pt[k][0], pt[k][1],
                    vram_rw(0, 8, 0, (uint32_t)pt[k][0], (uint32_t)pt[k][1], 0, 0), vram_rw(0x1C00, 8, 0x30, (uint32_t)pt[k][0], (uint32_t)pt[k][1], 0, 0));
        }
    }
    if (sDumpFrame == (int)sFrame) {
        fprintf(stderr, "  pixels: %u outside scissor, %u failed alpha test, %u failed depth test, %u written\n", sPix[0], sPix[1], sPix[2], sPix[3]);
    }
#if defined(PORT_PS3)
    if (sFrame < 4) {
        fprintf(stderr, "bt3: GSFRAME %u tags=%u vif=%u direct=%u gif=%u regs=%u verts=%u img=%u pix(out=%u alpha=%u depth=%u written=%u)\n",
                sFrame, sStat[0], sStat[1], sStat[2], sStat[3], sStat[4], sStat[5], sStat[6],
                sPix[0], sPix[1], sPix[2], sPix[3]);
        fflush(stderr);
    }
#endif
#if defined(PORT_PS3)
    if (sFrame == 0) { Port_StageTrace("chain_end: after dump check"); Port_StageTrace("chain_end: before clear"); }
#endif
#if defined(PORT_PS3)
    {
        static uint32_t frame32[512 * 448] __attribute__((aligned(64)));
        extern void Gs_StoreImage32(unsigned bp, unsigned w, unsigned h, uint32_t *xrgb);
        extern void Port_Ps3VideoPresent(const uint32_t *xrgb, uint32_t width, uint32_t height);
        uint64_t fr = gs.frame[0];
        uint32_t fbp = (uint32_t)(fr & 0x1FF);
        uint32_t fbw = (uint32_t)((fr >> 16) & 0x3F);
        uint32_t fpsm = (uint32_t)((fr >> 24) & 0x3F);
        int finished = sFinish;
        uint64_t st0;

        int sample;
        sFinish = 0;
        if (finished) {
            sLists++;
        }
#if defined(PORT_PS3)
        if (!finished) {
            static unsigned nolist;
            if (nolist < 12) {
                fprintf(stderr, "bt3: NOLIST %u frame=%u tags=%u vif=%u direct=%u gif=%u regs=%u verts=%u img=%u "
                                "pix(written=%u out=%u) xyoff=%016llx frame=%016llx\n",
                        nolist, sFrame, sStat[0], sStat[1], sStat[2], sStat[3], sStat[4], sStat[5], sStat[6],
                        sPix[3], sPix[0], (unsigned long long)gs.xyoffset[0], (unsigned long long)fr);
                fflush(stderr);
                nolist++;
            }
        }
#endif
        sample = finished && (sLists <= 40 || (sFrame >= 40 && sFrame <= 70) || sLists % 150 == 0);
        if (sample) {
            fprintf(stderr, "bt3: LIST %u frame=%u tags=%u vif=%u direct=%u gif=%u regs=%u verts=%u img=%u "
                            "pix(written=%u out=%u afail=%u dfail=%u) tri(tested=%u passed=%u) xyoff=%016llx frame=%016llx\n",
                    sLists, sFrame, sStat[0], sStat[1], sStat[2], sStat[3], sStat[4], sStat[5], sStat[6],
                    sPix[3], sPix[0], sPix[1], sPix[2], sTriTested, sTriPassed, (unsigned long long)gs.xyoffset[0], (unsigned long long)fr);
            fflush(stderr);
        }
        /* The accelerated backend presents its own target here, before the software path would de-swizzle
           and blit. gGs2dPresented then tells the block below to leave the frame alone. */
        if (finished && !GS_NO_PICTURE && fbw == 8 && fpsm == 0) {
            gs2d_frame_end();
        }
        if (finished && !GS_NO_PICTURE && fbw == 8 && fpsm == 0 && !gGs2dPresented) {
            st0 = now_ns();
            Gs_StoreImage32(fbp * 32, 512, 448, frame32);
            sProfStoreNs = now_ns() - st0;
            if (sample) {
                unsigned long long sum = 0; int k;
                for (k = 0; k < 512 * 448; k++) sum += frame32[k];
                fprintf(stderr, "bt3: LIST %u present sum=%llu first=%u,%u,%u\n", sLists, sum,
                        (frame32[0] >> 16) & 0xFF, (frame32[0] >> 8) & 0xFF, frame32[0] & 0xFF);
                fflush(stderr);
            }
            st0 = now_ns();
            Port_Ps3VideoPresent(frame32, 512, 448);
            sProfPresentNs = now_ns() - st0;
        }
        {
            int part = ListPart(PART_UPLOAD);
            up_settle();
            ListPart(part);
        }
        if (finished) {
            extern int Gs_Rsx3dNext(void); /* port/ps3/gs_rsx3d.c */
            int was = sGpu;

            sGpu = Gs_Rsx3dNext();
            if (sGpu != was) { /* what either knows about GS memory does not hold for what the other did there */
                uint32_t page;

                memset(sBlkId, 0, sizeof(sBlkId));
                memset(sUpCache, 0, sizeof(sUpCache));
                memset(sUpBlockWriter, 0, sizeof(sUpBlockWriter));
                for (page = 0; page < 512; page++) {
                    gGsPageHash[page] = page_mix(gGsPageHash[page], ++sUpSeq);
                }
            }
        }
    }
#endif
#if defined(PORT_PS3)
    if (sFrame == 0) { Port_StageTrace("chain_end: after clear"); Port_StageTrace("chain_end: before VU frame end"); }
#endif
    GsVu1_FrameEnd();
#if defined(PORT_PS3)
    if (sFrame == 0) { fprintf(stderr, "bt3: chain_end after VU frame end\n"); fflush(stderr); }
#endif
    if (sGpu) {
        GsGpu_FrameEnd();
    }
    screenshot();
#if defined(PORT_PS3)
    if (sFrame == 0) { fprintf(stderr, "bt3: chain_end after screenshot\n"); fflush(stderr); }
#endif
    if (sMissingTex != 0 && getenv("BT3_GS_VERBOSE") != NULL) {
        fprintf(stderr, "gs: frame %u: %u texel reads from textures that were never uploaded\n", sFrame, sMissingTex);
    }
    sMissingTex = 0;
#if defined(PORT_PS3)
    if (perf_log_on() && (sFrame % 10) == 0) {
        {
            /* Once: what this emulator gives us for a plain integer loop, to tell a slow loop from slow
               emulation. About four instructions an iteration. */
            static int done;
            if (!done) {
                static uint8_t ctex[65536];
                static uint32_t cpal[256];
                static uint32_t cbig[1 << 20], csmall[1 << 14];
                volatile uint32_t sink;
                uint32_t a = 1, b = 3, i;
                uint64_t c0;

                done = 1;
                for (i = 0; i < 65536u; i++) {
                    ctex[i] = (uint8_t)i;
                }
                for (i = 0; i < 256u; i++) {
                    cpal[i] = i * 0x010101u;
                }
                c0 = now_ns();
                for (i = 0; i < 10000000u; i++) {
                    a = a * 1664525u + 1013904223u;
                    b += a >> 16;
                }
                sink = a ^ b;
                fprintf(stderr, "bt3: CAL reg 10M %.1fms\n", (double)(now_ns() - c0) / 1e6);
                /* The pixel loop's memory pattern, into a 4 MB buffer (the frame buffer's size) and into a 64 KB
                   one (which fits a cache), to see what the stores and texture loads cost by themselves. */
                c0 = now_ns();
                for (i = 0; i < 10000000u; i++) {
                    cbig[i & 0xFFFFF] = cpal[ctex[i & 0xFFFF] & 255];
                }
                c0 = now_ns() - c0;
                sink = cbig[12345];
                fprintf(stderr, "bt3: CAL mem4M 10M %.1fms\n", (double)c0 / 1e6);
                c0 = now_ns();
                for (i = 0; i < 10000000u; i++) {
                    csmall[i & 0x3FFF] = cpal[ctex[i & 0xFFFF] & 255];
                }
                c0 = now_ns() - c0;
                sink = csmall[123];
                (void)sink;
                fprintf(stderr, "bt3: CAL mem64K 10M %.1fms\n", (double)c0 / 1e6);
                fflush(stderr);
            }
        }
        fprintf(stderr, "bt3: PROF frame=%u walk=%.1fms raster=%.1fms dec=%.1fms upload=%.1fms hash=%.1fms store=%.1fms present=%.1fms "
                        "begin=%.1fms list=%.1fms calls=%u "
                        "tri=%.1fms spr=%.1fms span=%.1fms sspan=%.1fms fill=%.1fms menu(t=%u p=%u near=%u col=%08x) msp(r=%u,%u o=%u,%u f=%u,%u g=%u,%u c=%u,%u) "
                        "vif=%.1fms gif=%.1fms vu=%.1fms tex=%.1fms rsx=%.1fms wait=%.1fms "
                        "prims=%u sprites=%u pix(w=%u out=%u) tri(t=%u p=%u f=%u s=%u) spr(f=%u s=%u) tex(4=%u 8=%u 16=%u 32=%u) blend=%u depth=%u alpha=%u mask=%u "
                        "dfunc=%u,%u,%u,%u dwrite=%u tgts=%u,%u,%u,%u,%u miss=%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u "
                        "stat(t=%u v=%u d=%u g=%u r=%u vt=%u i=%u) gifit=%u p=%u rl=%u im=%u nop=%u "
                        "ftx(dec=%u/%u/%u pal=%u hit=%u tex=%u rej=%u,%u,%u,%u,%u) m2d(hit=%u miss=%u norec=%u stale=%u map=%u/%u mapkb=%u) up(calls=%u hits=%u new=%u chg=%u gen=%u bytes=%llu hitbytes=%llu) "
                        "upfmt(4=%llu 8=%llu 16=%llu 32=%llu big=%u/%llu)\n",
                sFrame, (double)sProfWalkNs / 1e6, (double)sProfRasterNs / 1e6, (double)sProfDecodeNs / 1e6,
                part_ms(PART_UPLOAD), part_ms(PART_HASH),
                (double)sProfStoreNs / 1e6, (double)sProfPresentNs / 1e6,
                (double)sProfBeginNs / 1e6, (double)sProfGpuListNs / 1e6, sProfWalkCalls,
                (double)sProfTriNs / 1e6, (double)sProfSprNs / 1e6,
                (double)sProfSpanNs / 1e6, (double)sProfSprSpanNs / 1e6, (double)sProfFillNs / 1e6,
                sMenuTri, sMenuPix, sMenuNear, sMenuNearCol,
                sMenuPathPix[0], sMenuPathSpans[0], sMenuPathPix[1], sMenuPathSpans[1],
                sMenuPathPix[2], sMenuPathSpans[2], sMenuPathPix[3], sMenuPathSpans[3],
                sMenuPathPix[4], sMenuPathSpans[4],
                part_ms(PART_VIF), part_ms(PART_GIF), part_ms(PART_VU), part_ms(PART_TEXTURE), part_ms(PART_RSX), part_ms(PART_WAIT),
                sProfPrims, sProfSprites,
                sPix[3], sPix[0], sTriTested, sTriPassed, sFastTri, sSlowTri, sFastSpr, sSlowSpr,
                sProfTex[0], sProfTex[1], sProfTex[2], sProfTex[3],
                sProfBlend, sProfDepth, sProfAlpha, sProfMask,
                sProfDepthFunc[0], sProfDepthFunc[1], sProfDepthFunc[2], sProfDepthFunc[3], sProfDepthWrite,
                sProfTarget[0], sProfTarget[1], sProfTarget[2], sProfTarget[3], sProfTarget[4],
                sFastMiss[0], sFastMiss[1], sFastMiss[2], sFastMiss[3], sFastMiss[4], sFastMiss[5], sFastMiss[6], sFastMiss[7],
                sFastMiss[8], sFastMiss[9], sFastMiss[10], sFastMiss[11], sFastMiss[12], sFastMiss[13],
                sStat[0], sStat[1], sStat[2], sStat[3], sStat[4], sStat[5], sStat[6],
                sGifIters, sGifPacked, sGifReglist, sGifImage, sGifNop,
                sFastTexDecodes, sFastTexStale, sFastTexFresh, sFastTexPals, sFastTexHits, sFastTexTexels, sFastTexReject[0], sFastTexReject[1], sFastTexReject[2],
                sFastTexReject[3], sFastTexReject[4],
                sMenu2dHits, sMenu2dMisses, sMenu2dNoRec, sMenu2dStale,
                sMenu2dMapHit, sMenu2dMapNew, (unsigned)(sMenu2dMapBytes >> 10),
                sUpCalls, sUpHits, sUpNew, sUpChanged, sUpGen,
                (unsigned long long)sUpBytes, (unsigned long long)sUpHitBytes,
                (unsigned long long)sUpBytesFmt[0], (unsigned long long)sUpBytesFmt[1],
                (unsigned long long)sUpBytesFmt[2], (unsigned long long)sUpBytesFmt[3],
                sUpBigCount, (unsigned long long)sUpBigBytes);
        fflush(stderr);
        fprintf(stderr, "bt3: N2 skip=%u mat=%u fail=%u skipkb=%llu\n",
                sUpSkipCalls, sUpMaterialized, sUpMatFail, (unsigned long long)(sUpSkipBytes >> 10));
        fflush(stderr);
        fprintf(stderr, "bt3: MSPNS r=%.2fms o=%.2fms f=%.2fms g=%.2fms c=%.2fms "
                        "du(r=%x:%u,%x:%u f=%x:%u,%x:%u)\n",
                (double)sProfMspNs[0] / 1e6, (double)sProfMspNs[1] / 1e6, (double)sProfMspNs[2] / 1e6,
                (double)sProfMspNs[3] / 1e6, (double)sProfMspNs[4] / 1e6,
                (unsigned)sMspDu[0][0], sMspDuPix[0][0], (unsigned)sMspDu[0][1], sMspDuPix[0][1],
                (unsigned)sMspDu[2][0], sMspDuPix[2][0], (unsigned)sMspDu[2][1], sMspDuPix[2][1]);
        fflush(stderr);
        fprintf(stderr, "bt3: SPRSTATE test=%llx alpha=%llx zbuf=%llx frame=%llx prim=%llx tex0=%llx clamp=%llx\n",
                (unsigned long long)sSlow2Test, (unsigned long long)sSlow2Alpha, (unsigned long long)sSlow2Zbuf,
                (unsigned long long)sSlow2Frame, (unsigned long long)sSlow2Prim, (unsigned long long)sSlow2Tex0,
                (unsigned long long)sSlow2Clamp);
        fprintf(stderr, "bt3: TRISTATE test=%llx alpha=%llx zbuf=%llx frame=%llx prim=%llx tex0=%llx clamp=%llx\n",
                (unsigned long long)sTriTest, (unsigned long long)sTriAlpha, (unsigned long long)sTriZbuf,
                (unsigned long long)sTriFrame, (unsigned long long)sTriPrim, (unsigned long long)sTriTex0,
                (unsigned long long)sTriClamp);
        fprintf(stderr, "bt3: SLOWTRI test=%llx alpha=%llx zbuf=%llx frame=%llx prim=%llx tex0=%llx clamp=%llx\n",
                (unsigned long long)sSlowTest, (unsigned long long)sSlowAlpha, (unsigned long long)sSlowZbuf,
                (unsigned long long)sSlowFrame, (unsigned long long)sSlowPrim, (unsigned long long)sSlowTex0,
                (unsigned long long)sSlowClamp);
        fflush(stderr);
    }
    memset(sProfTex, 0, sizeof(sProfTex));
    memset(sProfTarget, 0, sizeof(sProfTarget));
    memset(sProfDepthFunc, 0, sizeof(sProfDepthFunc));
    memset(sFastMiss, 0, sizeof(sFastMiss));
    memset(sFastTexReject, 0, sizeof(sFastTexReject));
    sProfBlend = sProfDepth = sProfAlpha = sProfMask = sProfPrims = sProfSprites = sProfDepthWrite = 0;
    sFastTri = sSlowTri = sFastSpr = sSlowSpr = 0;
    sProfRasterNs = sProfWalkNs = sProfStoreNs = sProfPresentNs = sProfDecodeNs = 0;
    sProfBeginNs = sProfGpuListNs = 0;
    sProfWalkCalls = 0;
    sProfTriNs = sProfSprNs = 0;
    sProfSpanNs = sProfSprSpanNs = sProfFillNs = 0;
    sMenuTri = sMenuPix = sMenuNear = 0;
    sGifIters = sGifPacked = sGifReglist = sGifImage = sGifNop = 0;
    sFastTexDecodes = sFastTexPals = sFastTexHits = sFastTexTexels = sFastTexStale = sFastTexFresh = 0;
    sMenu2dHits = sMenu2dMisses = sMenu2dNoRec = sMenu2dStale = 0;
    sMenu2dMapHit = sMenu2dMapNew = 0;
    memset(sMenuPathPix, 0, sizeof(sMenuPathPix));
    memset(sMenuPathSpans, 0, sizeof(sMenuPathSpans));
    memset(sProfMspNs, 0, sizeof(sProfMspNs));
    memset(sMspDu, 0, sizeof(sMspDu));
    memset(sMspDuPix, 0, sizeof(sMspDuPix));
    sUpCalls = sUpHits = sUpNew = sUpChanged = sUpGen = 0;
    sUpBytes = sUpHitBytes = 0;
    memset(sUpBytesFmt, 0, sizeof(sUpBytesFmt));
    sUpBigCount = 0;
    sUpBigBytes = 0;
    memset(sPix, 0, sizeof(sPix));
    memset(sStat, 0, sizeof(sStat));
    sTriTested = sTriPassed = 0;
    if (sFrame == 0) { fprintf(stderr, "bt3: chain_end returned\n"); fflush(stderr); }
#else
    memset(sPix, 0, sizeof(sPix));
    memset(sStat, 0, sizeof(sStat));
    sTriTested = sTriPassed = 0;
#endif
}

/* The game reads a piece of a frame buffer back (sceGsExecStoreImage; the cross-fade of the fight's scenes takes the
   frame being shown, 512 x 224 at a time). `bp` in units of 64 pixels: 0xE00 a frame buffer (32 a page), 8 a row of
   512. Delivered as 3 bytes a pixel, top row first.
     - software renderer: from its GS memory;
     - GPU back end: the frame buffer's picture is read from the card once and kept for the calls that follow in the
       same frame (two halves), reduced to the GS's 512 x 448;
     - nothing drawn (tests) or the back end on a thread of its own: black, and the game is not told otherwise. */
void Gs_StoreImage(unsigned bp, unsigned w, unsigned h, unsigned char *rgb) {
    extern int GsGpu_ReadFrame(uint32_t fbp, uint8_t *rgba); /* gs_draw.c */
    static uint8_t kept[512 * 448 * 4];
    static unsigned keptFrame = ~0u, keptFbp = ~0u;
    unsigned fbp = bp / 0xE00 * 0x70, y0 = bp % 0xE00 / 8, x, y;

#if defined(PORT_PS3)
    Gs_RenderIdle(); /* (which renderer it is, too, is said at a list's end) */
#endif
    if (w > 512) { w = 512; }
    if (getenv("BT3_GS_VERBOSE") != NULL || getenv("BT3_STORE_LOG") != NULL) {
        fprintf(stderr, "gs: frame %u: the game reads %ux%u back from buffer %#x, row %u\n", sFrame, w, h, fbp, y0);
    }
    if (sGpu) {
        memset(rgb, 0, (size_t)w * h * 3); /* (left black if the card's copy is not there) */
        if (Gs_RenderThreaded() && GsGpu_BackendIsGl()) {
            return; /* (OpenGL on the render thread: its context is that thread's; the game gets black, as before) */
        }
        Gs_RenderIdle(); /* (the back end is the render thread's while it runs a list) */
        {
            /* First choice: the frame stays on the card as it was drawn and the cross-fade draws from that (the
               game is handed black, which it uploads and never shows). BT3_XFADE_READ=1: the game's own way. */
            extern int GsGpu_Snapshot(uint32_t fbp);
            static unsigned snapFrame = ~0u, snapFbp = ~0u;
            if (getenv("BT3_XFADE_READ") == NULL) {
                if (snapFrame == sFrame && snapFbp == fbp) {
                    return;
                }
                if (GsGpu_Snapshot(fbp)) {
                    snapFrame = sFrame;
                    snapFbp = fbp;
                    return;
                }
            }
        }
        if (keptFrame != sFrame || keptFbp != fbp) {
            if (!GsGpu_ReadFrame(fbp, kept)) {
                return;
            }
            keptFrame = sFrame;
            keptFbp = fbp;
        }
        for (y = 0; y < h && y0 + y < 448; y++) {
            for (x = 0; x < w; x++) {
                memcpy(rgb + (y * w + x) * 3, kept + ((y0 + y) * 512 + x) * 4, 3);
            }
        }
    } else if (gs_mode() != NULL) {
        /* The frame's own layout, straight from the address tables: this readback was 229k vram_rw calls a frame.
           (Only ever the 32-bit 512-wide picture: chain_end asks for it only then.) */
        if (y0 + h > 448) {
            memset(rgb, 0, (size_t)w * h * 3); /* (the rows past the buffer's end stay black) */
        }
        for (y = 0; y < h && y0 + y < 448; y++) {
            const uint16_t *off = sOff32[(y0 + y) & 31];
            uint32_t rowbase = (((uint32_t)fbp << 5) + ((uint32_t)(y0 + y) & ~0x1Fu) * 8u) << 6;
            for (x = 0; x < w; x++) {
                uint32_t c = sVram[(rowbase + (((uint32_t)x >> 6) << 11) + off[x & 63]) & 0xFFFFF];
#if defined(PORT_PS3)
                rgb[(y * w + x) * 3 + 0] = (uint8_t)c;
                rgb[(y * w + x) * 3 + 1] = (uint8_t)(c >> 8);
                rgb[(y * w + x) * 3 + 2] = (uint8_t)(c >> 16);
#else
                memcpy(rgb + (y * w + x) * 3, &c, 3);
#endif
            }
        }
    } else {
        memset(rgb, 0, (size_t)w * h * 3);
    }
}

/* The same picture as XRGB words (0xFFRRGGBB), for the RSX's scaled-image blitter: one 32-bit store a
   pixel instead of three bytes, and no CPU pass over the frame after this. */
void Gs_StoreImage32(unsigned bp, unsigned w, unsigned h, uint32_t *xrgb) {
    unsigned fbp = bp / 0xE00 * 0x70, y0 = bp % 0xE00 / 8, x, y;

    if (w > 512) { w = 512; }
    if (sGpu || gs_mode() == NULL) {
        memset(xrgb, 0, (size_t)w * h * 4);
        return;
    }
    /* The frame's own layout, straight from the address tables (see Gs_StoreImage). */
    if (y0 + h > 448) {
        memset(xrgb, 0, (size_t)w * h * 4);
    }
    for (y = 0; y < h && y0 + y < 448; y++) {
        const uint16_t *off = sOff32[(y0 + y) & 31];
        uint32_t rowbase = (((uint32_t)fbp << 5) + ((uint32_t)(y0 + y) & ~0x1Fu) * 8u) << 6;

        for (x = 0; x < w; x++) {
            uint32_t c = sVram[(rowbase + (((uint32_t)x >> 6) << 11) + off[x & 63]) & 0xFFFFF];
            /* Same channel order as Gs_StoreImage's PORT_PS3 branch: c's low byte is red. The byte reversal
               leaves RRGGBBAA, so a shift and an OR give the XRGB word (one reversal instead of six masks). */
            xrgb[(size_t)y * w + x] = (__builtin_bswap32(c) >> 8) | 0xFF000000u;
        }
    }
}

#if defined(PORT_PS3)
/* Presents a frame-buffer page (kept for the software GS tests: the movie path now presents the decoder's linear
   picture directly). `page` is the 8 KB page the upload wrote (0 or 112). */
void Gs_Ps3PresentPage(unsigned page) {
    static uint32_t frame32[512 * 448] __attribute__((aligned(64)));
    extern void Port_Ps3VideoPresent(const uint32_t *xrgb, uint32_t width, uint32_t height);

    Gs_StoreImage32(page * 32, 512, 448, frame32);
    Port_Ps3VideoPresent(frame32, 512, 448);
}
#endif

