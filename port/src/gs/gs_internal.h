/* Shared between the GS front end (gs_core.c: DMA chain -> VIF1 -> GIF -> registers, GS memory, software
   rasteriser) and the GPU back end (gs_gpu.c). */
#ifndef GS_INTERNAL_H
#define GS_INTERNAL_H
#include <stdint.h>

typedef struct GsVertex {
    float x, y;       /* frame-buffer pixels */
    uint32_t z;
    float s, t, q;    /* texture coordinates when PRIM.FST = 0 */
    int u, v;         /* texel coordinates, 12.4, when PRIM.FST = 1 */
    uint8_t r, g, b, a;
} GsVertex;

/* Decoded views of the registers the drawing paths read most. The raw 64-bit words stay authoritative and are
   kept exactly as written; every write also fills the matching struct, so a path can take a field once instead
   of shifting the word for every primitive. (Phase 1 of the RSX work: behaviour-neutral until the paths switch
   their reads over.) */
typedef struct GsPrim {
    uint8_t type;    /* 0 point, 1 line, 2 line strip, 3 triangle, 4 triangle strip, 5 fan, 6 sprite, 7 reserved */
    uint8_t gouraud; /* IIP */
    uint8_t texture; /* TME */
    uint8_t fog;     /* FGE */
    uint8_t abe;     /* alpha blending */
    uint8_t aa;      /* AA1 */
    uint8_t fst;     /* 0: s/t/q floats, 1: u/v 12.4 integers */
    uint8_t ctxt;
    uint8_t fix;
} GsPrim;

typedef struct GsTex0 {
    uint32_t tbp; /* base pointer, 256-byte blocks */
    uint8_t tbw;  /* buffer width, 64-pixel units */
    uint8_t psm;
    uint8_t tw, th; /* size as log2 */
    uint8_t tcc;    /* 0: RGB, 1: RGBA */
    uint8_t tfx;
    uint32_t cbp; /* CLUT base pointer, 256-byte blocks */
    uint8_t cpsm, csm, csa, cld;
} GsTex0;

typedef struct GsTex1 {
    uint8_t lcm, mxl, mmag, mmin, mtba, l, k, sl;
} GsTex1;

typedef struct GsAlpha {
    uint8_t a, b, c, d, fix;
} GsAlpha;

typedef struct GsFrame {
    uint32_t fbp;
    uint8_t fbw, psm;
    uint32_t fbmsk;
} GsFrame;

typedef struct GsScissor {
    uint16_t x0, x1, y0, y1;
} GsScissor;

typedef struct GsTest {
    uint8_t ate, atst, aref, afail, date, datm, zte, ztst;
} GsTest;

typedef struct GsZbuf {
    uint32_t zbp;
    uint8_t zpsm, zmsk;
} GsZbuf;

static inline void Gs_DecodePrim(uint64_t v, GsPrim *p) {
    p->type = (uint8_t)(v & 7);
    p->gouraud = (uint8_t)((v >> 3) & 1);
    p->texture = (uint8_t)((v >> 4) & 1);
    p->fog = (uint8_t)((v >> 5) & 1);
    p->abe = (uint8_t)((v >> 6) & 1);
    p->aa = (uint8_t)((v >> 7) & 1);
    p->fst = (uint8_t)((v >> 8) & 1);
    p->ctxt = (uint8_t)((v >> 9) & 1);
    p->fix = (uint8_t)((v >> 10) & 3);
}

static inline void Gs_DecodeTex0(uint64_t v, GsTex0 *t) {
    t->tbp = (uint32_t)(v & 0x3FFF);
    t->tbw = (uint8_t)((v >> 14) & 0x3F);
    t->psm = (uint8_t)((v >> 20) & 0x3F);
    t->tw = (uint8_t)((v >> 26) & 0x0F);
    t->th = (uint8_t)((v >> 30) & 0x0F);
    t->tcc = (uint8_t)((v >> 34) & 1);
    t->tfx = (uint8_t)((v >> 35) & 3);
    t->cbp = (uint32_t)((v >> 37) & 0x3FFF);
    t->cpsm = (uint8_t)((v >> 51) & 0x0F);
    t->csm = (uint8_t)((v >> 55) & 1);
    t->csa = (uint8_t)((v >> 56) & 0x1F);
    t->cld = (uint8_t)((v >> 61) & 7);
}

static inline void Gs_DecodeTex1(uint64_t v, GsTex1 *t) {
    t->lcm = (uint8_t)(v & 1);
    t->mxl = (uint8_t)((v >> 2) & 3);
    t->mmag = (uint8_t)((v >> 5) & 1);
    t->mmin = (uint8_t)((v >> 6) & 7);
    t->mtba = (uint8_t)((v >> 9) & 1);
    t->l = (uint8_t)((v >> 10) & 3);
    t->k = (uint8_t)((v >> 12) & 7);
    t->sl = (uint8_t)((v >> 19) & 3);
}

static inline void Gs_DecodeAlpha(uint64_t v, GsAlpha *a) {
    a->a = (uint8_t)(v & 3);
    a->b = (uint8_t)((v >> 2) & 3);
    a->c = (uint8_t)((v >> 4) & 3);
    a->d = (uint8_t)((v >> 6) & 3);
    a->fix = (uint8_t)((v >> 32) & 0xFF);
}

static inline void Gs_DecodeFrame(uint64_t v, GsFrame *f) {
    f->fbp = (uint32_t)(v & 0x1FF);
    f->fbw = (uint8_t)((v >> 16) & 0x3F);
    f->psm = (uint8_t)((v >> 24) & 0x3F);
    f->fbmsk = (uint32_t)(v >> 32);
}

static inline void Gs_DecodeScissor(uint64_t v, GsScissor *s) {
    s->x0 = (uint16_t)(v & 0x7FF);
    s->x1 = (uint16_t)((v >> 16) & 0x7FF);
    s->y0 = (uint16_t)((v >> 32) & 0x7FF);
    s->y1 = (uint16_t)((v >> 48) & 0x7FF);
}

static inline void Gs_DecodeTest(uint64_t v, GsTest *t) {
    t->ate = (uint8_t)(v & 1);
    t->atst = (uint8_t)((v >> 1) & 7);
    t->aref = (uint8_t)((v >> 4) & 0xFF);
    t->afail = (uint8_t)((v >> 12) & 3);
    t->date = (uint8_t)((v >> 14) & 1);
    t->datm = (uint8_t)((v >> 15) & 1);
    t->zte = (uint8_t)((v >> 16) & 1);
    t->ztst = (uint8_t)((v >> 17) & 3);
}

static inline void Gs_DecodeZbuf(uint64_t v, GsZbuf *z) {
    z->zbp = (uint32_t)(v & 0x1FF);
    z->zpsm = (uint8_t)((v >> 24) & 0x0F);
    z->zmsk = (uint8_t)((v >> 32) & 1);
}

typedef struct GsState {
    uint64_t prim;    /* the EFFECTIVE primitive attributes: PRIM, or PRIM's type with PRMODE's attributes (PRMODECONT) */
    uint64_t primRaw; /* PRIM as written */
    uint64_t rgbaq, st, uv, texa, prmodecont, prmode;
    uint64_t tex0[2], tex1[2], clamp[2], xyoffset[2], scissor[2], alpha[2], test[2], frame[2], zbuf[2];
    /* The same registers decoded (see above). Filled on every write and by Gs_Ps3InitState. */
    GsPrim primd;
    GsTex0 tex0d[2];
    GsTex1 tex1d[2];
    GsAlpha alphad[2];
    GsFrame framed[2];
    GsScissor scissord[2];
    GsTest testd[2];
    GsZbuf zbufd[2];
    uint64_t fba[2]; /* FBA: 1 = every pixel written gets alpha bit 7 set (the masks of the HUD bars) */
    uint64_t bitbltbuf, trxpos, trxreg, trxdir;
    float q;
    GsVertex vtx[3];
    int vcount; /* vertices in the queue */
    int strip;  /* vertices seen since the last PRIM write */
    /* host -> GS transfer in progress */
    int transfer;
    uint32_t tx, ty, tw, th, tpos;
} GsState;

extern GsState gGs;
extern uint32_t gGsPageGen[512]; /* bumped whenever an upload writes into that 8 KB page of GS memory */
extern uint32_t gGsUploads;      /* (PS3) and this one with any of them */
extern unsigned gGsFrame;

uint32_t Gs_PageHash(uint32_t page); /* content hash of an 8 KB page of GS memory */
int Gs_DecodeIndexed(uint32_t tbp, uint32_t tbw, uint32_t psm, uint32_t tw, uint32_t th, const uint32_t *palette, uint32_t *out, uint32_t pitch); /* (PS3) */
uint32_t Gs_BlocksHash(uint32_t blk, uint32_t count); /* (PS3) the same of some 256-byte blocks */
uint32_t Gs_VramRead(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y);
/* The 256-byte block of GS memory that holds the pixel (x, y) of that buffer (formats 0x00, 0x13, 0x14). */
const uint8_t *Gs_BlockPtr(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y);
extern unsigned gGsFbUploads;
void GsGpu_FbUpload(int second);
int Gs_PsmBits(uint32_t psm);
uint32_t Gs_Expand(uint32_t c, uint32_t psm); /* stored colour -> R | G << 8 | B << 16 | A << 24 */

void Gs_Gif(const uint8_t *p, uint32_t qwc, int le); /* GIF data for the GS (from VIF1 DIRECT or a VU1 kick) */

/* VU1 (gs_vu1.c): what VIF1 does to it, and running its programs. */
void GsVu1_SetCycle(uint32_t cl, uint32_t wl);
void GsVu1_SetBase(uint32_t v);
void GsVu1_SetOffset(uint32_t v);
void GsVu1_SetItop(uint32_t v);
void GsVu1_SetMode(uint32_t v);
void GsVu1_SetMask(uint32_t v);
void GsVu1_SetRow(const uint32_t *v);
void GsVu1_SetCol(const uint32_t *v);
void GsVu1_Program(uint32_t addr, const uint32_t *words, uint32_t count);
uint32_t GsVu1_UnpackWords(uint32_t cmd, uint32_t num);
void GsVu1_Unpack(uint32_t cmd, uint32_t num, uint32_t imm, const uint32_t *data);
void GsVu1_Call(int addr);
void GsVu1_FrameEnd(void);

/* GPU back end (gs_gpu.c). Primitive = PRIM type: 0 point, 1 line, 3 triangle, 6 sprite (strips and fans arrive
   as single lines / triangles). The state to draw with is gGs. */
int GsGpu_Init(void);
void GsGpu_Draw(int type, int ctx, const GsVertex *v);
/* A vertex program run as a shader: `count` strip vertices of 48 bytes (position + weight, normal, texture
   coordinates) with the program's constants (VU memory quadwords 0..23); layer 0 or 1. The GS state is gGs. */
int GsGpu_Enabled(void);
void GsGpu_DrawVu0(int layer, int ctx, const float *vertices, uint32_t count, const float *consts);
void GsGpu_DrawVu4(int ctx, const float *vertices, uint32_t count, const float *consts);
void GsGpu_DrawVu6(int ctx, const float *vertices, uint32_t count, const float *consts);
void Gs_RegWrite(uint32_t addr, uint64_t d);
#if defined(PORT_PS3)
int GsVu1_Mesh(const uint32_t *w, uint32_t words);      /* a block of VIF codes that is a model's: drawn (1), or not one */
uint32_t Gs_BlockSum(const uint32_t *w, uint32_t words); /* its content */
float *GsGpu_MeshRoom(uint32_t count, uint32_t *first); /* video memory for a model's vertices, 12 floats each; NULL: full */
void GsGpu_MeshKeep(uint32_t count);                    /* so many of them are used */
void GsGpu_MeshReset(void);                             /* none is in use any more */
void GsGpu_DrawMesh(int layer, int ctx, uint32_t first, uint32_t count, const float *consts); /* layer -1: program 4 */
#endif
void GsGpu_Native(int effect); /* marker register 0x7F: a native effect goes here */
void GsGpu_FrameEnd(void);
/* The game is re-running frames it has already shown (online play after a late input; the save / restore test):
   nothing of them is to be seen or heard. The frame's list is still walked, because it also carries the texture
   uploads and vertex programs that later frames count on, but no draw is recorded, nothing is shown, and no
   sound starts. (gs/state.c) */
extern int gPortResim;
/* The frame being computed is not shown because the machine is behind (gs_draw.c: frame skipping). Its drawing
   is left out the way a re-run frame's is; the game itself (and its sound) go on as always. */
extern int gsSkipFrame;
#define GS_NO_PICTURE (gPortResim || gsSkipFrame)

/* gs_core.c: with the render thread (BT3_GS_THREAD), waits until it has finished the list it runs, before the
   game's thread touches what the thread uses (GS memory and registers, the back end). At once without it, or on
   the render thread itself. */
void Gs_RenderIdle(void);
int Gs_RenderThreaded(void);  /* the render thread is on */
int Gs_OnRenderThread(void);  /* and this is it */
int GsGpu_BackendIsGl(void);  /* gs_draw.c: the OpenGL back end is the one running */

/* Settings are read from the environment all over the renderer, some of them for every batch a model sends
   (tens of thousands of times per frame). The C library's getenv is cheap on Linux and slow on Windows (a lock
   and a case-insensitive search of a much larger environment): there it cost more than half of a frame. In the
   renderer's files getenv is this instead: the answer for a name is looked up once and remembered. (Nothing here
   changes the environment while the game runs.) */
#include <stdlib.h>
const char *Port_GetEnv(const char *name);
/* Each place a variable is asked for remembers its answer (the names are literals; the environment does not
   change while the game runs). Asked in the middle of drawing, the search in Port_GetEnv was 3% of a frame. */
#define getenv(name) (__extension__({ static const char *v_; static int k_; if (!k_) { v_ = Port_GetEnv(name); k_ = 1; } v_; }))

#endif
