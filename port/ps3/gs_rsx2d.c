/*
 * The RSX 2D backend, phase 2.
 *
 * The software rasteriser in gs_core.c remains the reference. This backend owns a
 * 512 x 448 (padded to 512 x 512 for a power-of-two texture) local-memory target,
 * draws the menu primitives with a Cg program, and presents the target with a
 * textured quad into the display's picture rectangle.
 *
 * test_rsx2d=1 is the bring-up mode: it draws a checkerboard and a coloured quad,
 * so the target, the shader pair, the texture path and the present/flip path can be
 * checked on hardware before any game geometry is involved. test_rsx2d=2 clears the
 * target only. test_rsx2d=3 draws the game's own 2D primitives: every primitive of
 * a frame must be claimed for the frame to be presented, so a state this backend
 * cannot reproduce exactly leaves the software reference in charge of that frame.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/systime.h>
#include <rsx/rsx.h>
#include <rsx/gcm_sys.h>
#include "gs/gs_internal.h"
#include "gs/gs_2d.h"
#include "gs/menu2d_shaders.h"
#include "ps3video.h"

#define RSX2D_W 512
#define RSX2D_FRAME_H 448
#define RSX2D_TARGET_H 512 /* power of two; only the top 448 rows are presented */
#define RSX2D_MAX_VERTS 16384
#define RSX2D_TEX_SLOTS 256
#define RSX2D_TEX_POOL_SIZE (64u * 1024u * 1024u)

/* The texture pool is an atlas: pages are ordinary A8R8G8B8 textures, and an
   uploaded picture is a sub-rectangle of one. Every draw in a page then samples the
   same descriptor, so a menu frame binds at most RSX2D_ATLAS_PAGES textures instead
   of one per picture. (RPCS3 re-reads a texture resource on each descriptor switch;
   that cost was what kept the menus at 57 FPS.) Pictures are stacked vertically with
   a one-texel border that replicates the edges, so linear filtering at the picture's
   edge samples the same colours the GS's clamp would. */
#define RSX2D_ATLAS_W 2048
#define RSX2D_ATLAS_H 4096
#define RSX2D_ATLAS_PITCH (RSX2D_ATLAS_W * 4u)
#define RSX2D_ATLAS_BYTES (RSX2D_ATLAS_PITCH * RSX2D_ATLAS_H)
#define RSX2D_POOL_PAGES (RSX2D_TEX_POOL_SIZE / RSX2D_ATLAS_BYTES)
/* One page is kept out of the atlas for pictures too wide to have a border column. */
#define RSX2D_ATLAS_PAGES (RSX2D_POOL_PAGES - 1u)
#define RSX2D_FALLBACK_PAGE RSX2D_ATLAS_PAGES
/* The last two rows of the atlas hold a white block, so a solid primitive can be drawn
   with the atlas descriptor instead of switching to a separate 1x1 texture. */
#define RSX2D_WHITE_X 0u
#define RSX2D_WHITE_Y (RSX2D_ATLAS_H - 2u)
#define RSX2D_ATLAS_USABLE_H (RSX2D_ATLAS_H - 2u)

/* The GS's colour unit is 0x80 = 1.0, while the RSX works in 0..255 = 0..1. The
   shader multiplies the texture by the vertex colour, so the colour carries the
   factor: a modulated pixel is (Ct * Cv) >> 7, and the blend's alpha is in 0x80
   units too. (See gs.frag in the PC back end for the same k.) */
#define GS_COLOR_K (255.0f / 128.0f)

typedef struct {
    float x, y;    /* pixels, top-left origin */
    float u, v;
    float r, g, b, a;
    /* The GS modulation factor (colour / 128), carried in TEXCOORD1 because the RSX
       clamps the COLOR interpolator to 1.0 and the GS lets a 0xFF vertex colour
       overdrive a 0x80 palette entry to white. */
    float mr, mg, mb, ma;
} Rsx2dVertex;

/* One uploaded A8R8G8B8 texture. The software cache hands the backend palette
   indices and palette words; the upload expands them once, because the RSX has no
   paletted texture format and a per-pixel palette lookup costs far too much. A
   palette change re-expands the same indices into the same slot. */
typedef struct {
    int valid;
    uint32_t serial;
    uint64_t content;  /* the upload source's bytes: the expansion is valid while this is unchanged */
    uint64_t pal_gen;
    uint64_t texa;
    uint32_t w, h;
    uint32_t psm, tbw; /* the sampling format: a cross-format source expands differently */
    uint32_t map_id;   /* the cross-format permutation's identity; 0 when the source is direct */
    const uint8_t *owner; /* the upload source the slot was expanded from: frees the slot from the record serial */
    uint32_t off;      /* byte offset of the picture's first texel in the pool */
    uint32_t size;     /* allocated bytes, including the border rows */
    uint32_t page;     /* atlas page (its descriptor is shared by every slot on it) */
    uint32_t col;      /* allocation rectangle's first column (the left border column) */
    uint32_t row;      /* allocation rectangle's first row (the top border row) */
    uint32_t cols;     /* allocation width: w + 2 */
    uint32_t rows;     /* allocation height: h + 2 */
    int standalone;    /* the draw needs the sampler's own wrap: out-of-range texture coordinates */
    unsigned frame;    /* last frame that drew with this texture */
    gcmTexture tex;
} Rsx2dTexSlot;

/* The state one primitive is drawn with. */
typedef struct {
    const gcmTexture *tex;
    uint32_t tw, th;
    int atlas;         /* tex is an atlas page: u/v are offset by ax/ay in page texels */
    uint32_t ax, ay;   /* the picture's first texel in the page */
    float u0, v0;      /* the UV a solid primitive samples (a white texel in the atlas) */
    int mode;          /* 0 textured, 3 solid (the 1x1 white texture) */
    int textured;
    int tfx;
    int blend;
    int filter;        /* 0 nearest, 1 linear */
    int wrap_s, wrap_t;
    uint32_t sx, sy, sw, sh;
    int empty;         /* the scissor (or the texture's alpha) leaves nothing to draw */
} Rsx2dDraw;

static gcmContextData *sCtx;
static int sReady;
static int sMode;
static int sShadow; /* test_rsx2d_shadow: draw to the target but let the software path present too */
static int sSkipDraw = -1; /* test_rsx2d_skipdraw: refuse game draws, still present the target */

/* Test_rsx2d_skipdraw isolates the present quad from the game's draw commands: the backend
   presents a cleared target each frame with no texture/sprite commands queued. */
static int rsx2d_skipdraw(void) {
    if (sSkipDraw < 0) {
        extern int Port_Setting(const char *name, int def);

        sSkipDraw = Port_Setting("test_rsx2d_skipdraw", 0) != 0;
    }
    return sSkipDraw;
}

/* test_rsx2d_div: submit only every Nth draw (still claiming it), to measure what a draw costs
   the GPU/emulator without changing the CPU-side state path. Temporary. */
static int rsx2d_div(void) {
    static int div = -1;

    if (div < 0) {
        extern int Port_Setting(const char *name, int def);

        div = Port_Setting("test_rsx2d_div", 1);
        if (div < 1) {
            div = 1;
        }
    }
    return div;
}

static Rsx2dVertex *sVerts;
static uint32_t sVertOff;
static uint32_t sVertCount;

static void *sTarget;
static uint32_t sTargetOff;
static void *sDepth;
static uint32_t sDepthOff;
static gcmTexture sTargetTex;

static void *sWhite;
static uint32_t sWhiteOff;
static gcmTexture sWhiteTex;
static void *sCheck;
static uint32_t sCheckOff;
static gcmTexture sCheckTex;

static Rsx2dTexSlot *sTexSlots;
static uint8_t *sTexPool;
static uint32_t sTexPoolOff;
static gcmTexture sAtlasTex[RSX2D_ATLAS_PAGES]; /* one descriptor per page: the point of the atlas */
static unsigned sTexFrame; /* the frame whose draws may still sample the uploaded textures */
static int sTexReset; /* the cache filled: clear it at the next frame start, when the RSX is done */

static rsxVertexProgram *sVpo;
static rsxFragmentProgram *sFpo;
static void *sVpUcode;
static uint32_t sVpSize;
static void *sFpUcode;
static uint32_t sFpSize;
static void *sFpBuffer;
static uint32_t sFpOffset;
static rsxProgramConst *sXform;
static uint8_t sAttrPos, sAttrUv, sAttrCol, sAttrInfo;

static unsigned sClaimed, sRefused;
static unsigned sRefuseLog;
static unsigned sTexHits, sTexExpands; /* temporary N1 diagnosis: texture-slot reuse vs re-expansion */
static unsigned sDrawRuns;             /* temporary batching diagnosis: RSX draws per 60 frames */
static unsigned sTexExpandTexels, sTexExpandUs; /* temporary: how much the re-expansions cost */
static unsigned sTexMissPal; /* temporary: a miss whose only difference was the palette generation */
static unsigned sTexOwnerReuse, sTexOwnerBusy, sTexOwnerNew; /* temporary N3 diagnosis */
static unsigned sTexContentHits; /* temporary N4: an exact hit whose upload serial changed but whose bytes did not */
static unsigned sUVOut; /* temporary: draws whose coordinates need a standalone texture's wrap */
static uint64_t sProfBeginNs, sProfWaitNs, sProfStateNs, sProfSubmitNs; /* temporary: frame phases */
static unsigned sTexMissTexa, sTexMissMap, sTexMissSerial; /* temporary: why an exact key missed */
static int sFrameOpen; /* a game frame can arrive as several GS lists; count them as one */
static int sFirstDraw;

/* GCM state is sticky, so a draw only has to resend what changed. The menus submit about
   350 small draws a frame and most of them share the previous texture, scissor and blend
   state; writing every command for every draw was a measurable part of the frame. */
typedef struct {
    int tex_valid;
    uint32_t tex_off;
    uint16_t tex_w, tex_h;
    uint32_t tex_pitch;
    uint8_t tex_format;
    uint64_t tex_gen;
    int filter, wrap_s, wrap_t;
    int scissor_valid;
    uint16_t sx, sy, sw, sh;
    int blend;
} Rsx2dPassState;
static Rsx2dPassState sPass;
static uint64_t sTexGen; /* bumped whenever an uploaded texture's contents change */
static int sTexDirty;    /* texels were written since the last cache invalidation */

static int rsx2d_trace_on(void);
static uint64_t rsx2d_timebase(void);
static unsigned rsx2d_elapsed_ms(uint64_t from, uint64_t to);
static unsigned rsx2d_elapsed_us(uint64_t from, uint64_t to);
static int probe_finish(const char *what, unsigned frame);
static void rsx2d_log_slow_draw(const char *what, unsigned frame, uint64_t t0,
                                uint64_t tState, const Rsx2dDraw *d, uint32_t verts);

extern int gGsMainFbp; /* gs_sony.c: the frame buffer the game shows */

/* A8R8G8B8 identity remap: the bytes in memory are A,R,G,B, matching the words the
   software path's palettes already hold. */
static uint32_t texture_remap(void) {
    return (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) |
           (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
           (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) |
           (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT) |
           (GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_B_SHIFT) |
           (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) |
           (GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_R_SHIFT) |
           (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_A_SHIFT);
}

void Rsx_TextureDesc(gcmTexture *t, uint32_t offset, uint16_t w, uint16_t h, uint8_t format) {
    memset(t, 0, sizeof(*t));
    t->format = (uint8_t)(format | GCM_TEXTURE_FORMAT_LIN);
    t->mipmap = 1; /* the register counts levels; one level is a non-mipmapped texture */
    t->dimension = GCM_TEXTURE_DIMS_2D;
    t->cubemap = GCM_FALSE;
    t->remap = texture_remap();
    t->width = w;
    t->height = h;
    t->depth = 1;
    t->location = GCM_LOCATION_RSX;
    t->pitch = ((uint32_t)w * 4u + 15u) & ~15u; /* linear textures want a 16-byte pitch */
    t->offset = offset;
}

static void surface_desc(gcmSurface *sf, uint32_t offset, uint32_t pitch,
                         uint32_t w, uint32_t h, uint32_t format) {
    memset(sf, 0, sizeof(*sf));
    sf->colorFormat = format;
    sf->colorTarget = GCM_SURFACE_TARGET_0;
    sf->colorLocation[0] = GCM_LOCATION_RSX;
    sf->colorOffset[0] = offset;
    sf->colorPitch[0] = pitch;
    sf->colorLocation[1] = sf->colorLocation[2] = sf->colorLocation[3] = GCM_LOCATION_RSX;
    sf->colorPitch[1] = sf->colorPitch[2] = sf->colorPitch[3] = 64;
    sf->depthFormat = GCM_SURFACE_ZETA_Z16;
    sf->depthLocation = GCM_LOCATION_RSX;
    sf->depthOffset = sDepthOff;
    sf->depthPitch = w * 2; /* must cover the pass' width: the present pass is 1280 wide */
    sf->type = GCM_SURFACE_TYPE_LINEAR;
    sf->antiAlias = GCM_SURFACE_CENTER_1;
    sf->width = w;
    sf->height = h;
    sf->x = 0;
    sf->y = 0;
    rsxSetSurface(sCtx, sf);
}

/* Bind the shared vertex layout once per pass. Every draw appends to the same ring, so a
   draw only needs its first vertex index; the old per-draw invalidate plus four binds were
   pure overhead. The cache is invalidated once per pass because the ring is rewritten every
   frame. */
static void bind_vertex_layout(void) {
    rsxInvalidateVertexCache(sCtx);
    rsxBindVertexArrayAttrib(sCtx, sAttrPos, 0, sVertOff + offsetof(Rsx2dVertex, x),
                             sizeof(Rsx2dVertex), 2,
                             GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(sCtx, sAttrUv, 0, sVertOff + offsetof(Rsx2dVertex, u),
                             sizeof(Rsx2dVertex), 2,
                             GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(sCtx, sAttrCol, 0, sVertOff + offsetof(Rsx2dVertex, r),
                             sizeof(Rsx2dVertex), 4,
                             GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(sCtx, sAttrInfo, 0, sVertOff + offsetof(Rsx2dVertex, mr),
                             sizeof(Rsx2dVertex), 4,
                             GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
}

/* One pass' viewport and programs. The vertex program maps pixel coordinates with
   xform = {2/w, -2/h, -1, 1}, so the same program works for the target and the display. */
static void begin_pass(uint32_t w, uint32_t h) {
    f32 xform[4] = {2.0f / (f32)w, -2.0f / (f32)h, -1.0f, 1.0f};
    f32 scale[4] = {(f32)w * 0.5f, (f32)h * -0.5f, 0.5f, 0.0f};
    f32 offset[4] = {(f32)w * 0.5f, (f32)h * 0.5f, 0.5f, 0.0f};

    rsxSetViewport(sCtx, 0, 0, (u16)w, (u16)h, 0.0f, 1.0f, scale, offset);
    rsxSetScissor(sCtx, 0, 0, (u16)w, (u16)h);
    rsxSetColorMask(sCtx, GCM_COLOR_MASK_R | GCM_COLOR_MASK_G | GCM_COLOR_MASK_B | GCM_COLOR_MASK_A);
    rsxSetColorMaskMrt(sCtx, 0);
    rsxSetShadeModel(sCtx, GCM_SHADE_MODEL_SMOOTH);
    rsxSetDepthTestEnable(sCtx, GCM_FALSE);
    rsxSetDepthWriteEnable(sCtx, 0);
    rsxSetCullFaceEnable(sCtx, GCM_FALSE);
    rsxSetBlendEnable(sCtx, GCM_FALSE);
    rsxSetBlendFunc(sCtx, GCM_SRC_ALPHA, GCM_ONE_MINUS_SRC_ALPHA,
                    GCM_SRC_ALPHA, GCM_ONE_MINUS_SRC_ALPHA);
    rsxSetBlendEquation(sCtx, GCM_FUNC_ADD, GCM_FUNC_ADD);
    rsxSetUserClipPlaneControl(sCtx, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE,
                               GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE,
                               GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE);
    rsxLoadVertexProgram(sCtx, sVpo, sVpUcode);
    rsxSetVertexProgramParameter(sCtx, sVpo, sXform, xform);
    rsxLoadFragmentProgramLocation(sCtx, sFpo, sFpOffset, GCM_LOCATION_RSX);

    /* The pass changed the render target and programs: forget the sticky state so the next
       draw resends its own, then bind the shared vertex layout. */
    sPass.tex_valid = 0;
    sPass.scissor_valid = 0;
    sPass.filter = -1;
    sPass.blend = 0;
    bind_vertex_layout();
}

static void bind_texture(const gcmTexture *tex, int filter, int wraps, int wrapt) {
    int desc_changed, content_changed;

    desc_changed = !sPass.tex_valid || sPass.tex_off != tex->offset ||
                   sPass.tex_w != tex->width || sPass.tex_h != tex->height ||
                   sPass.tex_pitch != tex->pitch || sPass.tex_format != tex->format;
    content_changed = sPass.tex_gen != sTexGen;
    if (desc_changed) {
        /* Switching to a different texture does not stale the cache: its lines are tagged
           by address, and this is a different block of local memory. Only a write to a block
           the GPU may have sampled needs the flush below (expensive: once per draw before). */
        rsxLoadTexture(sCtx, 0, tex);
        sPass.tex_valid = 1;
        sPass.tex_off = tex->offset;
        sPass.tex_w = tex->width;
        sPass.tex_h = tex->height;
        sPass.tex_pitch = tex->pitch;
        sPass.tex_format = tex->format;
        sPass.tex_gen = sTexGen;
    }
    if (content_changed || sTexDirty) {
        /* A palette change re-expanded the same slot in place, or a new upload landed in a
           block the cache may still hold: the cached texels are stale. */
        rsxInvalidateTextureCache(sCtx, GCM_INVALIDATE_TEXTURE);
        sTexDirty = 0;
        sPass.tex_gen = sTexGen;
    }
    if (desc_changed || sPass.filter != filter ||
        sPass.wrap_s != wraps || sPass.wrap_t != wrapt) {
        rsxTextureControl(sCtx, 0, GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
        rsxTextureFilter(sCtx, 0, 0,
                         filter ? GCM_TEXTURE_LINEAR : GCM_TEXTURE_NEAREST,
                         filter ? GCM_TEXTURE_LINEAR : GCM_TEXTURE_NEAREST,
                         GCM_TEXTURE_CONVOLUTION_QUINCUNX);
        rsxTextureWrapMode(sCtx, 0, (u8)wraps, (u8)wrapt, GCM_TEXTURE_CLAMP_TO_EDGE, 0,
                           GCM_TEXTURE_ZFUNC_LESS, 0);
        sPass.filter = filter;
        sPass.wrap_s = wraps;
        sPass.wrap_t = wrapt;
    }
}

/* First fit for a rectangle in the atlas pages. Live slots are disjoint. Candidate rows
   are the page top and the bottom edge of every live rectangle: any gap starts at one of
   those rows. Only expansion pays this; steady-state menu frames hit existing slots. */
static int atlas_alloc(uint32_t aw, uint32_t ah, uint32_t *out_page,
                       uint32_t *out_col, uint32_t *out_row) {
    uint32_t xs[RSX2D_TEX_SLOTS], xe[RSX2D_TEX_SLOTS];
    uint32_t p, i, j, n, k, cand, best_y, best_x;

    for (p = 0; p < RSX2D_ATLAS_PAGES; p++) {
        best_y = RSX2D_ATLAS_USABLE_H;
        best_x = RSX2D_ATLAS_W;
        for (k = 0; k <= RSX2D_TEX_SLOTS; k++) {
            if (k == 0) {
                cand = 0;
            } else {
                Rsx2dTexSlot *s = &sTexSlots[k - 1u];

                if (!s->valid || s->page != p) {
                    continue;
                }
                cand = s->row + s->rows;
            }
            if (cand + ah > RSX2D_ATLAS_USABLE_H) {
                continue;
            }
            n = 0;
            for (i = 0; i < RSX2D_TEX_SLOTS; i++) {
                Rsx2dTexSlot *s = &sTexSlots[i];

                if (!s->valid || s->page != p) {
                    continue;
                }
                if (s->row >= cand + ah || s->row + s->rows <= cand) {
                    continue;
                }
                j = n++;
                while (j > 0 && xs[j - 1] > s->col) {
                    xs[j] = xs[j - 1];
                    xe[j] = xe[j - 1];
                    j--;
                }
                xs[j] = s->col;
                xe[j] = s->col + s->cols;
            }
            {
                uint32_t cur = 0;

                for (i = 0; i < n; i++) {
                    if (xs[i] >= cur + aw) {
                        break;
                    }
                    if (xe[i] > cur) {
                        cur = xe[i];
                    }
                }
                if (cur + aw <= RSX2D_ATLAS_W &&
                    (cand < best_y || (cand == best_y && cur < best_x))) {
                    best_y = cand;
                    best_x = cur;
                }
            }
        }
        if (best_y < RSX2D_ATLAS_USABLE_H) {
            *out_page = p;
            *out_col = best_x;
            *out_row = best_y;
            return 1;
        }
    }
    return 0;
}

/* Expand the software cache's palette indices to the A8R8G8B8 texels the RSX samples.
   The palette word is R | G << 8 | B << 16 | A << 24; the A8R8G8B8 texel is the same
   word with R and B exchanged, and its alpha is doubled so that 0x80 (the GS's 1.0)
   is 1.0 for the RSX blend. The key includes the palette generation, so a palette
   change re-expands the same indices into the same slot. */
static uint32_t expand_texel(const uint32_t *pal, uint32_t idx) {
    uint32_t c = pal[idx];
    uint32_t a = c >> 24;
    uint32_t r = c & 0xFF, g = (c >> 8) & 0xFF, b = (c >> 16) & 0xFF;

    if (a >= 0x80) {
        a = 0xFF;
    } else {
        a *= 2;
    }
    return (a << 24) | (r << 16) | (g << 8) | b;
}

/* First fit for a wide picture in the reserved fallback page. Only pictures too wide
   for an atlas slot live there, so the scan covers a handful of slots. */
static uint32_t fallback_alloc(uint32_t bytes) {
    uint32_t base = RSX2D_FALLBACK_PAGE * RSX2D_ATLAS_BYTES;
    uint32_t off[RSX2D_TEX_SLOTS], size[RSX2D_TEX_SLOTS];
    uint32_t n = 0, i, j, cur = base;

    for (i = 0; i < RSX2D_TEX_SLOTS; i++) {
        if (!sTexSlots[i].valid || sTexSlots[i].page != RSX2D_FALLBACK_PAGE) {
            continue;
        }
        j = n++;
        while (j > 0 && off[j - 1] > sTexSlots[i].off) {
            off[j] = off[j - 1];
            size[j] = size[j - 1];
            j--;
        }
        off[j] = sTexSlots[i].off;
        size[j] = sTexSlots[i].size;
    }
    for (i = 0; i < n; i++) {
        if (off[i] - cur >= bytes) {
            return cur;
        }
        if (off[i] + size[i] > cur) {
            cur = off[i] + size[i];
        }
    }
    return (base + RSX2D_ATLAS_BYTES - cur >= bytes) ? cur : 0xFFFFFFFFu;
}

static Rsx2dTexSlot *texture_slot(const Gs2dTexture *src, int standalone) {
    Rsx2dTexSlot *slot, *victim;
    uint32_t i, x, y, pitch, rows, at, page = 0, row = 0;
    uint32_t col = 0, cols = 0, entries, lut[256];
    int atlas;
    uint64_t ex0;
    static Rsx2dTexSlot *last;
    static uint32_t last_serial, last_w, last_h, last_psm, last_tbw, last_map_id;
    static uint64_t last_content, last_pal_gen, last_texa;
    static int last_standalone;
    /* A slot is the same texture when it came from the same bytes: the menus write several static
       pictures to one scratch block in turn, so the upload's serial changes while the picture does not.
       Without a hash (the mirror-decoded fallback) the decode's serial is the best identity there is. */
    uint64_t content = src->content;

    /* The menus sample 350 draws from only ~19 decoded textures, usually the same one
       several draws in a row. Skip the 256-entry LUT build and slot scan for that case. */
    if (last != NULL && last->valid &&
        last_content == content && last_pal_gen == src->pal_gen &&
        last_texa == src->texa && last_w == src->width &&
        last_h == src->height && last_psm == src->psm &&
        last_tbw == src->tbw && last_map_id == src->map_id &&
        last_standalone == standalone &&
        (content != 0 || last_serial == src->serial)) {
        last->frame = sTexFrame;
        return last;
    }

    entries = src->psm == 0x13 ? 256u : 16u;
    for (i = 0; i < entries; i++) {
        lut[i] = expand_texel(src->pal, i);
    }

    for (i = 0; i < RSX2D_TEX_SLOTS; i++) {
        slot = &sTexSlots[i];
        if (slot->valid &&
            (content != 0 ? slot->content == content
                          : slot->content == 0 && slot->serial == src->serial) &&
            slot->pal_gen == src->pal_gen && slot->texa == src->texa &&
            slot->w == src->width && slot->h == src->height &&
            slot->psm == src->psm && slot->tbw == src->tbw && slot->map_id == src->map_id &&
            slot->standalone == standalone) {
            slot->frame = sTexFrame;
            if (content != 0 && slot->serial != src->serial) {
                sTexContentHits++;
            }
            last = slot; last_serial = src->serial; last_content = content; last_pal_gen = src->pal_gen;
            last_texa = src->texa; last_w = src->width; last_h = src->height;
            last_psm = src->psm; last_tbw = src->tbw; last_map_id = src->map_id;
            last_standalone = standalone;
            sTexHits++;
            return slot;
        }
    }
    /* Temporary: which part of the exact key moved. The expansion does not use texa, so a
       texa-only miss is a re-expansion that changes no texel. */
    for (i = 0; i < RSX2D_TEX_SLOTS; i++) {
        slot = &sTexSlots[i];
        if (!slot->valid || slot->w != src->width || slot->h != src->height ||
            slot->psm != src->psm || slot->tbw != src->tbw) {
            continue;
        }
        if (slot->serial == src->serial && slot->pal_gen == src->pal_gen &&
            slot->map_id == src->map_id && slot->texa != src->texa) {
            sTexMissTexa++;
            break;
        }
        if (slot->serial == src->serial && slot->texa == src->texa &&
            slot->map_id == src->map_id && slot->pal_gen != src->pal_gen) {
            sTexMissPal++;
            break;
        }
        if (slot->serial == src->serial && slot->texa == src->texa &&
            slot->pal_gen == src->pal_gen && slot->map_id != src->map_id) {
            sTexMissMap++;
            break;
        }
        if (slot->serial != src->serial && slot->texa == src->texa &&
            slot->pal_gen == src->pal_gen && slot->map_id == src->map_id) {
            sTexMissSerial++;
            break;
        }
    }

    /* A palette change re-expands the same indices in place, and so does a new upload serial for the
       same source: an animated texture keeps one slot instead of allocating one per content stamp,
       which used to fill the 256 slots and thrash the static menu textures out of the cache. A slot
       already sampled this frame is left alone, because a draw in flight may still read it. */
    {
        const uint8_t *owner = src->src != NULL ? src->src : (const uint8_t *)src->idx;
        int ownerSeen = 0;

        slot = NULL;
        for (i = 0; i < RSX2D_TEX_SLOTS; i++) {
            Rsx2dTexSlot *cand = &sTexSlots[i];

            if (!cand->valid || cand->owner != owner ||
                cand->w != src->width || cand->h != src->height ||
                cand->psm != src->psm || cand->tbw != src->tbw || cand->map_id != src->map_id ||
                cand->standalone != standalone) {
                continue;
            }
            ownerSeen = 1;
            if (cand->frame != sTexFrame) {
                slot = cand;
                break;
            }
        }
        if (slot != NULL) {
            page = slot->page;
            col = slot->col;
            row = slot->row;
            cols = slot->cols;
            rows = slot->rows;
            atlas = page < RSX2D_ATLAS_PAGES;
            pitch = atlas ? RSX2D_ATLAS_PITCH : ((slot->w * 4u + 15u) & ~15u);
            at = slot->off;
            sTexOwnerReuse++;
            goto expand;
        }
        if (ownerSeen) {
            sTexOwnerBusy++;
        } else {
            sTexOwnerNew++;
        }
    }

    /* Take a free slot, else the least recently used one that no draw of this frame has
       sampled. Everything older is safe: the frame starts after the previous flip, so the
       RSX has finished with the previous frame's textures. */
    slot = NULL;
    for (i = 0; i < RSX2D_TEX_SLOTS; i++) {
        if (!sTexSlots[i].valid) {
            slot = &sTexSlots[i];
            break;
        }
    }
    if (slot == NULL) {
        for (i = 0; i < RSX2D_TEX_SLOTS; i++) {
            if (sTexSlots[i].frame == sTexFrame) {
                continue;
            }
            if (slot == NULL || sTexSlots[i].frame < slot->frame) {
                slot = &sTexSlots[i];
            }
        }
        if (slot != NULL) {
            slot->valid = 0;
        }
    }
    if (slot == NULL) {
        /* Every slot drew this frame: wait for the next frame boundary rather than blocking
           in rsxFinish while this frame's flip may still be pending. */
        if (!sTexReset) {
            fprintf(stderr, "bt3: rsx2d: texture cache full; deferring reset\n");
            fflush(stderr);
        }
        sTexReset = 1;
        return NULL;
    }

    /* Fit the picture as a rectangle of the atlas, with one replicated border row above
       and below and one border column on each side. A 1024-wide GS texture does not fit
       those two columns, and a draw whose coordinates leave the picture needs the
       sampler's own repeat/clamp: both go to the reserved fallback page. */
    cols = src->width + 2u;
    rows = src->height + 2u;
    atlas = !standalone && (cols <= RSX2D_ATLAS_W && rows <= RSX2D_ATLAS_USABLE_H);
    for (;;) {
        if (atlas) {
            if (atlas_alloc(cols, rows, &page, &col, &row)) {
                at = page * RSX2D_ATLAS_BYTES + (row + 1u) * RSX2D_ATLAS_PITCH + (col + 1u) * 4u;
                pitch = RSX2D_ATLAS_PITCH;
                break;
            }
        } else {
            cols = rows = 0;
            col = 0;
            pitch = (src->width * 4u + 15u) & ~15u;
            at = fallback_alloc(pitch * src->height);
            if (at != 0xFFFFFFFFu) {
                page = RSX2D_FALLBACK_PAGE;
                row = 0;
                break;
            }
        }
        /* Fragmentation can leave no run even with free rows: drop older pictures of this
           class. They are not sampled by this frame. */
        victim = NULL;
        for (i = 0; i < RSX2D_TEX_SLOTS; i++) {
            Rsx2dTexSlot *cand = &sTexSlots[i];

            if (!cand->valid || cand->frame == sTexFrame) {
                continue;
            }
            if (atlas ? (cand->page >= RSX2D_ATLAS_PAGES) : (cand->page != RSX2D_FALLBACK_PAGE)) {
                continue;
            }
            if (victim == NULL || cand->frame < victim->frame) {
                victim = cand;
            }
        }
        if (victim == NULL) {
            if (!sTexReset) {
                fprintf(stderr, "bt3: rsx2d: texture pool full; deferring reset\n");
                fflush(stderr);
            }
            sTexReset = 1;
            return NULL;
        }
        victim->valid = 0;
    }
    slot->page = page;
    slot->col = col;
    slot->row = row;
    slot->cols = cols;
    slot->rows = rows;
    slot->off = at;
    slot->size = atlas ? cols * rows * 4u : pitch * src->height;

expand:
    ex0 = rsx2d_timebase();
    sTexGen++;
    for (y = 0; y < src->height; y++) {
        uint32_t *dst = (uint32_t *)(void *)(sTexPool + at + (size_t)y * pitch);

        if (src->map != NULL) {
            /* N1 cross-format: the map names the source byte (and, for 4-bit, the nibble) each texel's
               index comes from. */
            const uint32_t *m = src->map + (size_t)y * src->width;

            if (src->psm == 0x13) {
                for (x = 0; x < src->width; x++) {
                    dst[x] = lut[src->src[m[x] >> 1]];
                }
            } else {
                for (x = 0; x < src->width; x++) {
                    uint32_t e = m[x];
                    uint32_t b = src->src[e >> 1];

                    dst[x] = lut[(e & 1u) ? (b >> 4) : (b & 15u)];
                }
            }
        } else if (src->src != NULL) {
            /* N1: the upload's linear source. 8-bit: one byte a texel; 4-bit: two texels a byte, low nibble
               first (the order the GS unpacks them in). */
            if (src->src_psm == 0x13) {
                const uint8_t *s = src->src + (size_t)y * src->src_w;

                for (x = 0; x < src->width; x++) {
                    dst[x] = lut[s[x]];
                }
            } else {
                const uint8_t *s = src->src + (size_t)y * ((src->src_w + 1u) / 2u);

                for (x = 0; x < src->width; x += 2) {
                    uint32_t b = s[x >> 1];

                    dst[x] = lut[b & 15u];
                    if (x + 1 < src->width) {
                        dst[x + 1] = lut[b >> 4];
                    }
                }
            }
        } else {
            const uint8_t *s = src->idx + (size_t)y * src->width;

            for (x = 0; x < src->width; x++) {
                uint32_t idx = s[x];
                if (entries == 16u) {
                    idx &= 15u;
                }
                dst[x] = lut[idx];
            }
        }
    }

    if (atlas) {
        /* The sampler clamps to the page, not to the picture, so the texels just outside
           the picture repeat its edge: bilinear filtering then matches the GS's clamp. */
        uint32_t *first = (uint32_t *)(void *)(sTexPool + at);
        uint32_t *lastrow = (uint32_t *)(void *)(sTexPool + at + (size_t)(src->height - 1u) * pitch);
        uint32_t *above = first - (RSX2D_ATLAS_PITCH / 4u);
        uint32_t *below = lastrow + (RSX2D_ATLAS_PITCH / 4u);

        for (y = 0; y < src->height; y++) {
            uint32_t *r = (uint32_t *)(void *)(sTexPool + at + (size_t)y * pitch);

            r[-1] = r[0];
            r[src->width] = r[src->width - 1u];
        }
        for (x = 0; x < src->width; x++) {
            above[x] = first[x];
            below[x] = lastrow[x];
        }
        above[-1] = above[0];
        above[src->width] = above[src->width - 1u];
        below[-1] = below[0];
        below[src->width] = below[src->width - 1u];
    }

    slot->valid = 1;
    sTexDirty = 1;
    slot->serial = src->serial;
    slot->content = content;
    slot->pal_gen = src->pal_gen;
    slot->texa = src->texa;
    slot->w = src->width;
    slot->h = src->height;
    slot->psm = src->psm;
    slot->tbw = src->tbw;
    slot->map_id = src->map_id;
    slot->standalone = standalone;
    slot->owner = src->src != NULL ? src->src : (const uint8_t *)src->idx;
    slot->frame = sTexFrame;
    if (atlas) {
        slot->tex = sAtlasTex[page];
    } else {
        Rsx_TextureDesc(&slot->tex, sTexPoolOff + at, (uint16_t)src->width, (uint16_t)src->height,
                     GCM_TEXTURE_FORMAT_A8R8G8B8);
    }
    last = slot; last_serial = src->serial; last_content = content; last_pal_gen = src->pal_gen;
    last_texa = src->texa; last_w = src->width; last_h = src->height;
    last_psm = src->psm; last_tbw = src->tbw; last_map_id = src->map_id;
    sTexExpands++;
    sTexExpandTexels += src->width * src->height;
    sTexExpandUs += rsx2d_elapsed_us(ex0, rsx2d_timebase());
    return slot;
}

/* The colour the shader multiplies the texture by. Textured TFX = 0 is the GS's
   modulation (both factors in 0x80 units, so k each); TFX = 1 takes the texture as
   it is; an untextured primitive has its flat colour and the blend's alpha. */
static void vertex_color(const Rsx2dDraw *d, uint32_t c, float *out) {
    float r = (float)(c & 0xFF) / 255.0f;
    float g = (float)((c >> 8) & 0xFF) / 255.0f;
    float b = (float)((c >> 16) & 0xFF) / 255.0f;
    float a = (float)(c >> 24) / 255.0f;

    if (d->textured) {
        if (d->tfx == 0) {
            r *= GS_COLOR_K;
            g *= GS_COLOR_K;
            b *= GS_COLOR_K;
            a *= GS_COLOR_K;
        } else {
            r = g = b = 1.0f;
            a = 1.0f;
        }
    } else {
        a *= GS_COLOR_K;
    }
    out[0] = r; out[1] = g; out[2] = b; out[3] = a;
}

static float tex_u(const Rsx2dDraw *d, int u) {
    if (d->atlas) {
        return ((float)d->ax + (float)u / 16.0f) / (float)RSX2D_ATLAS_W;
    }
    return (float)u / 16.0f / (float)d->tw;
}

static float tex_v(const Rsx2dDraw *d, int v) {
    if (d->atlas) {
        return ((float)d->ay + (float)v / 16.0f) / (float)RSX2D_ATLAS_H;
    }
    return (float)v / 16.0f / (float)d->th;
}

/* Consecutive draws with the same texture and pipeline state are one triangle list: the
   vertices are already contiguous in the frame's ring, so the only thing that forced a
   separate draw was calling rsxDrawVertexArray per primitive. On RPCS3 every draw costs
   tens of microseconds, and a menu frame has hundreds. */
static uint32_t sRunFirst, sRunCount;

static void flush_run(void) {
    if (sRunCount != 0) {
        rsxDrawVertexArray(sCtx, GCM_TYPE_TRIANGLES, sRunFirst, sRunCount);
        sRunCount = 0;
        sDrawRuns++;
    }
}

static int submit(const Rsx2dVertex *v, uint32_t n, const Rsx2dDraw *d) {
    Rsx2dVertex *dst;
    uint32_t i;
    int same;

    if (d->empty) {
        return 1;
    }
    {
        int div = rsx2d_div();

        if (div > 1) {
            static unsigned n;

            if ((n++ % (unsigned)div) != 0u) {
                return 1;
            }
        }
    }
    if (sVertCount + n > RSX2D_MAX_VERTS) {
        /* A frame's draws must fit in the ring: the frame is reset at its start, after the
           flip wait, so this only means the budget is too small. Refuse the frame rather
           than blocking in rsxFinish while the previous flip may still be pending. */
        fprintf(stderr, "bt3: rsx2d: vertex budget exceeded (%u + %u); refusing frame\n",
                sVertCount, n);
        fflush(stderr);
        return 0;
    }
    dst = sVerts + sVertCount;
    for (i = 0; i < n; i++) {
        dst[i] = v[i];
    }

    /* A paletted draw does its own filtering on the expanded colours, so the index
       texture itself is always sampled nearest; the palette atlas is nearest too. */
    same = sRunCount != 0 && sPass.tex_valid &&
           sPass.tex_off == d->tex->offset && sPass.tex_w == d->tex->width &&
           sPass.tex_h == d->tex->height && sPass.tex_pitch == d->tex->pitch &&
           sPass.tex_format == d->tex->format &&
           sPass.filter == d->filter && sPass.wrap_s == d->wrap_s && sPass.wrap_t == d->wrap_t &&
           sPass.tex_gen == sTexGen && !sTexDirty &&
           sPass.scissor_valid && sPass.sx == d->sx && sPass.sy == d->sy &&
           sPass.sw == d->sw && sPass.sh == d->sh &&
           sPass.blend == d->blend;
    if (!same) {
        flush_run();
        bind_texture(d->tex, d->filter, d->wrap_s, d->wrap_t);
        if (!sPass.scissor_valid || sPass.sx != d->sx || sPass.sy != d->sy ||
            sPass.sw != d->sw || sPass.sh != d->sh) {
            rsxSetScissor(sCtx, (u16)d->sx, (u16)d->sy, (u16)d->sw, (u16)d->sh);
            sPass.scissor_valid = 1;
            sPass.sx = (uint16_t)d->sx;
            sPass.sy = (uint16_t)d->sy;
            sPass.sw = (uint16_t)d->sw;
            sPass.sh = (uint16_t)d->sh;
        }
        if (sPass.blend != d->blend) {
            rsxSetBlendEnable(sCtx, d->blend ? GCM_TRUE : GCM_FALSE);
            sPass.blend = d->blend;
        }
        sRunFirst = sVertCount;
    }
    /* The layout was bound once in begin_pass; the run supplies its first index at flush. */
    sRunCount += n;
    sVertCount += n;
    return 1;
}

static void draw_quad(float x0, float y0, float x1, float y1,
                      float u0, float v0, float u1, float v1,
                      float r, float g, float b, float a, const gcmTexture *tex,
                      uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh) {
    Rsx2dVertex v[6];
    Rsx2dDraw d;
    uint32_t i;

    v[0].x = x0; v[0].y = y0; v[0].u = u0; v[0].v = v0;
    v[1].x = x1; v[1].y = y0; v[1].u = u1; v[1].v = v0;
    v[2].x = x1; v[2].y = y1; v[2].u = u1; v[2].v = v1;
    v[3].x = x0; v[3].y = y0; v[3].u = u0; v[3].v = v0;
    v[4].x = x1; v[4].y = y1; v[4].u = u1; v[4].v = v1;
    v[5].x = x0; v[5].y = y1; v[5].u = u0; v[5].v = v1;
    for (i = 0; i < 6; i++) {
        v[i].r = r; v[i].g = g; v[i].b = b; v[i].a = a;
        v[i].mr = 1.0f; v[i].mg = 1.0f; v[i].mb = 1.0f; v[i].ma = 1.0f;
    }
    d.tex = tex;
    d.tw = d.th = 1;
    d.atlas = 0;
    d.ax = d.ay = 0;
    d.u0 = d.v0 = 0.0f;
    d.mode = 0;
    d.textured = 0;
    d.tfx = 0;
    d.blend = 0;
    d.filter = 1;
    d.wrap_s = d.wrap_t = GCM_TEXTURE_CLAMP_TO_EDGE;
    d.sx = sx; d.sy = sy; d.sw = sw; d.sh = sh;
    d.empty = 0;
    (void)submit(v, 6, &d);
}

/* The state a menu primitive is drawn with, or a reason it cannot be. The checks
   mirror the software fast paths' conditions; anything else is left to the reference
   (and makes the whole frame fall back, so the two never mix). */
static const char *draw_state(int ctx, int textured, Rsx2dDraw *d,
                              int umin, int umax, int vmin, int vmax) {
    const GsPrim *pd = &gGs.primd;
    const GsTest *td = &gGs.testd[ctx];
    const GsZbuf *zd = &gGs.zbufd[ctx];
    const GsFrame *fd = &gGs.framed[ctx];
    const GsTex0 *t0 = &gGs.tex0d[ctx];
    const GsTex1 *t1 = &gGs.tex1d[ctx];
    const GsAlpha *al = &gGs.alphad[ctx];
    const GsScissor *sc = &gGs.scissord[ctx];
    uint32_t wms, wmt;
    int sx0, sx1, sy0, sy1;

    if (fd->psm != 0 || fd->fbmsk != 0) {
        return "frame format";
    }
    if (fd->fbw != 8) {
        return "frame width";
    }
    if (gGsMainFbp < 0 || (int)fd->fbp != gGsMainFbp) {
        return "not the shown frame buffer";
    }
    if (td->ate) {
        return "alpha test";
    }
    if (td->zte && (td->ztst != 1 || zd->zpsm != 1)) {
        return "depth test";
    }
    if (pd->fog) {
        return "fog";
    }
    if (pd->abe) {
        if (al->a != 0 || al->b != 1 || al->c != 0 || al->d != 1) {
            return "alpha register";
        }
        d->blend = 1;
    } else {
        d->blend = 0;
    }

    d->empty = 0;
    if (textured) {
        Gs2dTexture src;
        Rsx2dTexSlot *slot;
        int standalone;

        if (!pd->texture || !pd->fst) {
            return "texture coordinates";
        }
        if (t0->tcc != 1) {
            return "texture alpha";
        }
        if (t0->tfx > 1) {
            return "texture function";
        }
        wms = (uint32_t)(gGs.clamp[ctx] & 3);
        wmt = (uint32_t)((gGs.clamp[ctx] >> 2) & 3);
        if (wms > 1 || wmt > 1) {
            return "texture wrap";
        }
        if (!Gs_2dTexture(ctx, &src)) {
            return "texture";
        }
        /* A palette entry above alpha 1.0 makes the GS's blend saturate past the
           source; a GPU blend factor stops at 1.0, so a blended draw cannot match. */
        if (d->blend && src.alpha_hi) {
            return "texture alpha above 1";
        }
        /* The atlas only replicates one texel of border. A coordinate outside the
           picture would sample its neighbour instead of wrapping or clamping to the
           picture, so such a draw binds a standalone texture whose sampler does the
           wrap itself. */
        standalone = umin < 0 || vmin < 0 ||
                     umax > (int)src.width * 16 || vmax > (int)src.height * 16;
        if (standalone) {
            sUVOut++;
        }
        slot = texture_slot(&src, standalone);
        if (slot == NULL) {
            return "texture";
        }
        d->tw = slot->w;
        d->th = slot->h;
        if (slot->page < RSX2D_ATLAS_PAGES) {
            d->tex = &sAtlasTex[slot->page];
            d->atlas = 1;
            d->ax = slot->col + 1u; /* the picture starts after its border column */
            d->ay = slot->row + 1u; /* and after its border row */
            /* The shader wraps inside the picture when the GS asks for it; repeating
               the whole page would sample the atlas's other pictures. */
            d->wrap_s = d->wrap_t = GCM_TEXTURE_CLAMP_TO_EDGE;
        } else {
            d->tex = &slot->tex;
            d->atlas = 0;
            d->ax = d->ay = 0;
            d->wrap_s = wms == 0 ? GCM_TEXTURE_REPEAT : GCM_TEXTURE_CLAMP_TO_EDGE;
            d->wrap_t = wmt == 0 ? GCM_TEXTURE_REPEAT : GCM_TEXTURE_CLAMP_TO_EDGE;
        }
        d->u0 = d->v0 = 0.0f;
        d->textured = 1;
        d->tfx = t0->tfx;
        d->filter = (t1->mmag || (t1->mmin & 1)) ? 1 : 0;
        d->mode = 0;
        if (src.alpha_none) {
            d->empty = 1;
        }
    } else {
        if (pd->texture) {
            return "texture disabled";
        }
        /* Solid primitives sample the white block at the bottom of the atlas, so the whole
           target pass uses one descriptor instead of switching to a separate 1x1 texture. */
        d->tex = &sAtlasTex[0];
        d->tw = d->th = 1;
        d->atlas = 1;
        d->ax = RSX2D_WHITE_X;
        d->ay = RSX2D_WHITE_Y;
        d->u0 = ((float)RSX2D_WHITE_X + 0.5f) / (float)RSX2D_ATLAS_W;
        d->v0 = ((float)RSX2D_WHITE_Y + 0.5f) / (float)RSX2D_ATLAS_H;
        d->mode = 3;
        d->textured = 0;
        d->tfx = 0;
        d->filter = 0;
        d->wrap_s = d->wrap_t = GCM_TEXTURE_CLAMP_TO_EDGE;
    }

    sx0 = sc->x0; sx1 = sc->x1; sy0 = sc->y0; sy1 = sc->y1;
    if (sx0 < 0) sx0 = 0;
    if (sy0 < 0) sy0 = 0;
    if (sx1 > RSX2D_W - 1) sx1 = RSX2D_W - 1;
    if (sy1 > RSX2D_FRAME_H - 1) sy1 = RSX2D_FRAME_H - 1;
    if (sx1 < sx0 || sy1 < sy0) {
        d->empty = 1;
        sx0 = sy0 = 0;
        sx1 = sy1 = 0;
    }
    d->sx = (uint32_t)sx0;
    d->sy = (uint32_t)sy0;
    d->sw = (uint32_t)(sx1 - sx0 + 1);
    d->sh = (uint32_t)(sy1 - sy0 + 1);
    return NULL;
}

static void refuse(int ctx, int type, const char *why) {
    sRefused++;
    if (sRefuseLog < 32) {
        sRefuseLog++;
        fprintf(stderr, "bt3: rsx2d: refused type %d: %s (fbp %u/%d tbp %04x psm %02x tw %u th %u "
                        "tfx %u tcc %u abe %u alpha %llx test %llx)\n",
                type, why, (unsigned)gGs.framed[ctx].fbp, gGsMainFbp,
                (unsigned)gGs.tex0d[ctx].tbp, (unsigned)gGs.tex0d[ctx].psm,
                1u << gGs.tex0d[ctx].tw, 1u << gGs.tex0d[ctx].th,
                (unsigned)gGs.tex0d[ctx].tfx, (unsigned)gGs.tex0d[ctx].tcc,
                (unsigned)gGs.primd.abe, (unsigned long long)gGs.alpha[ctx],
                (unsigned long long)gGs.test[ctx]);
        fflush(stderr);
    }
}

static int rsx2d_point(int ctx, const GsVertex *v) {
    (void)ctx; (void)v;
    if (rsx2d_skipdraw()) {
        return 0;
    }
    refuse(ctx, 0, "point");
    return 0;
}

static int rsx2d_line(int ctx, const GsVertex *a, const GsVertex *b) {
    (void)a; (void)b;
    if (rsx2d_skipdraw()) {
        return 0;
    }
    refuse(ctx, 1, "line");
    return 0;
}

static int rsx2d_triangle(int ctx, const GsVertex *a, const GsVertex *b, const GsVertex *c) {
    Rsx2dDraw d;
    Rsx2dVertex v[3];
    const char *why;
    uint32_t cols[3];
    uint64_t t0 = 0, tState = 0;
    uint64_t p0, p1, p2;
    int i, umin, umax, vmin, vmax;

    if (rsx2d_skipdraw() || !sReady || sMode < 3) {
        return 0;
    }
    if (rsx2d_trace_on()) {
        t0 = rsx2d_timebase();
    }
    umin = umax = a->u;
    vmin = vmax = a->v;
    if (b->u < umin) umin = b->u;
    if (b->u > umax) umax = b->u;
    if (b->v < vmin) vmin = b->v;
    if (b->v > vmax) vmax = b->v;
    if (c->u < umin) umin = c->u;
    if (c->u > umax) umax = c->u;
    if (c->v < vmin) vmin = c->v;
    if (c->v > vmax) vmax = c->v;
    p0 = rsx2d_timebase();
    why = draw_state(ctx, gGs.primd.texture, &d, umin, umax, vmin, vmax);
    p1 = rsx2d_timebase();
    sProfStateNs += p1 - p0;
    if (why != NULL) {
        refuse(ctx, 3, why);
        return 0;
    }
    if (t0 != 0) {
        tState = rsx2d_timebase();
    }
    if (!gGs.primd.gouraud) {
        cols[0] = cols[1] = cols[2] = (uint32_t)c->r | (uint32_t)c->g << 8 |
                                     (uint32_t)c->b << 16 | (uint32_t)c->a << 24;
    } else {
        cols[0] = (uint32_t)a->r | (uint32_t)a->g << 8 | (uint32_t)a->b << 16 | (uint32_t)a->a << 24;
        cols[1] = (uint32_t)b->r | (uint32_t)b->g << 8 | (uint32_t)b->b << 16 | (uint32_t)b->a << 24;
        cols[2] = (uint32_t)c->r | (uint32_t)c->g << 8 | (uint32_t)c->b << 16 | (uint32_t)c->a << 24;
    }
    {
        const GsVertex *src[3] = {a, b, c};

        for (i = 0; i < 3; i++) {
            float col[4];

            vertex_color(&d, cols[i], col);
            v[i].x = src[i]->x;
            v[i].y = src[i]->y;
            v[i].u = d.textured ? tex_u(&d, src[i]->u) : d.u0;
            v[i].v = d.textured ? tex_v(&d, src[i]->v) : d.v0;
            v[i].r = v[i].g = v[i].b = v[i].a = 1.0f;
            v[i].mr = col[0]; v[i].mg = col[1]; v[i].mb = col[2]; v[i].ma = col[3];
        }
    }
    if (!submit(v, 3, &d)) {
        refuse(ctx, 3, "vertex budget");
        return 0;
    }
    p2 = rsx2d_timebase();
    sProfSubmitNs += p2 - p1;
    sClaimed++;
    if (!sFirstDraw) {
        sFirstDraw = 1;
        fprintf(stderr, "bt3: rsx2d: first draw tri (%d,%d) (%d,%d) (%d,%d) "
                        "col %d %d %d %d tex %d scissor %u,%u %ux%u empty %d\n",
                (int)v[0].x, (int)v[0].y, (int)v[1].x, (int)v[1].y, (int)v[2].x, (int)v[2].y,
                (int)(v[0].r * 255.0f), (int)(v[0].g * 255.0f), (int)(v[0].b * 255.0f), (int)(v[0].a * 255.0f),
                d.textured, d.sx, d.sy, d.sw, d.sh, d.empty);
        fflush(stderr);
    }
    if (t0 != 0) {
        rsx2d_log_slow_draw("tri", sTexFrame, t0, tState, &d, 3);
    }
    return sShadow ? 0 : 1;
}

static int rsx2d_sprite(int ctx, const GsVertex *a, const GsVertex *b) {
    Rsx2dDraw d;
    Rsx2dVertex v[6];
    const GsVertex *l, *r;
    const char *why;
    float col[4];
    float ytop, ybot, vtop, vbot;
    uint32_t c;
    uint64_t t0 = 0, tState = 0;
    uint64_t p0, p1, p2;
    int i;

    if (rsx2d_skipdraw() || !sReady || sMode < 3) {
        return 0;
    }
    if (rsx2d_trace_on()) {
        t0 = rsx2d_timebase();
    }
    /* draw_sprite sorts the pair by x for the u interpolation, but takes the colour
       of the second vertex as it arrived. The v interpolation is anchored on the
       x-sorted pair (draw_sprite_fast uses the swapped a/b) and runs from the first
       vertex's y to the second's, so the top and bottom corners take the v of the
       left and right vertices in that order. */
    l = a->x <= b->x ? a : b;
    r = l == a ? b : a;
    if (a->y <= b->y) {
        ytop = a->y; ybot = b->y; vtop = l->v; vbot = r->v;
    } else {
        ytop = b->y; ybot = a->y; vtop = r->v; vbot = l->v;
    }
    p0 = rsx2d_timebase();
    why = draw_state(ctx, gGs.primd.texture, &d,
                     l->u < r->u ? l->u : r->u, l->u > r->u ? l->u : r->u,
                     (int)vtop < (int)vbot ? (int)vtop : (int)vbot,
                     (int)vtop > (int)vbot ? (int)vtop : (int)vbot);
    p1 = rsx2d_timebase();
    sProfStateNs += p1 - p0;
    if (why != NULL) {
        refuse(ctx, 6, why);
        return 0;
    }
    if (t0 != 0) {
        tState = rsx2d_timebase();
    }
    c = (uint32_t)b->r | (uint32_t)b->g << 8 | (uint32_t)b->b << 16 | (uint32_t)b->a << 24;
    vertex_color(&d, c, col);

    v[0].x = l->x; v[0].y = ytop; v[0].u = d.textured ? tex_u(&d, l->u) : d.u0; v[0].v = d.textured ? tex_v(&d, (int)vtop) : d.v0;
    v[1].x = r->x; v[1].y = ytop; v[1].u = d.textured ? tex_u(&d, r->u) : d.u0; v[1].v = v[0].v;
    v[2].x = r->x; v[2].y = ybot; v[2].u = d.textured ? tex_u(&d, r->u) : d.u0; v[2].v = d.textured ? tex_v(&d, (int)vbot) : d.v0;
    v[3] = v[0];
    v[4] = v[2];
    v[5].x = l->x; v[5].y = ybot; v[5].u = d.textured ? tex_u(&d, l->u) : d.u0; v[5].v = v[2].v;
    for (i = 0; i < 6; i++) {
        v[i].r = v[i].g = v[i].b = v[i].a = 1.0f;
        v[i].mr = col[0]; v[i].mg = col[1]; v[i].mb = col[2]; v[i].ma = col[3];
    }
    if (!submit(v, 6, &d)) {
        refuse(ctx, 6, "vertex budget");
        return 0;
    }
    p2 = rsx2d_timebase();
    sProfSubmitNs += p2 - p1;
    sClaimed++;
    if (t0 != 0) {
        rsx2d_log_slow_draw("sprite", sTexFrame, t0, tState, &d, 6);
    }
    return sShadow ? 0 : 1;
}

static void draw_test_pattern(void) {
    gcmSurface sf;

    surface_desc(&sf, sTargetOff, RSX2D_W * 4, RSX2D_W, RSX2D_TARGET_H, GCM_SURFACE_A8R8G8B8);
    begin_pass(RSX2D_W, RSX2D_FRAME_H);
    rsxSetClearColor(sCtx, 0xFF204080);
    rsxClearSurface(sCtx, GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A);
    if (sMode == 2) {
        /* Clear-only bring-up: the present quad should show this colour, which proves
           the target clear, the texture upload and the textured quad all at once. */
        return;
    }

    /* The checkerboard's red 16x16 corner is at the top left: it shows whether the
       target's y axis and the texture's v axis both run downwards. */
    draw_quad(0.0f, 0.0f, 512.0f, 448.0f, 0.0f, 0.0f, 1.0f, 1.0f,
              1.0f, 1.0f, 1.0f, 1.0f, &sCheckTex, 0, 0, RSX2D_W, RSX2D_FRAME_H);
    draw_quad(64.0f, 64.0f, 256.0f, 192.0f, 0.0f, 0.0f, 1.0f, 1.0f,
              1.0f, 0.2f, 0.2f, 1.0f, &sWhiteTex, 0, 0, RSX2D_W, RSX2D_FRAME_H);
}

static int present(unsigned frame) {
    uint32_t offset, pitch, w, h, rx, ry, rw, rh;
    uint32_t *display;
    gcmSurface sf;

    if (Port_Ps3VideoBeginRsx(&offset, &pitch, &w, &h, &display) != 0) {
        rsxFlushBuffer(sCtx);
        return 0;
    }
    /* The target was just rendered into; the WAIT_FOR_IDLE orders those writes before the
       texture unit samples the target in the quad below. */
    rsxSetWaitForIdle(sCtx);
    surface_desc(&sf, offset, pitch, w, h, GCM_SURFACE_X8R8G8B8);
    begin_pass(w, h);
    if (sMode == 2) {
        /* Green display clear: whatever the present quad fails to cover stays green, so the
           dump separates "RSX never wrote to the display" from "the quad is wrong". */
        rsxSetClearColor(sCtx, 0xFF00FF00);
        rsxClearSurface(sCtx, GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A);
    }
    Port_Ps3VideoPictureRect(&rx, &ry, &rw, &rh);
    if (sMode == 2) {
        /* A small quad keeps most of the green clear visible. */
        draw_quad(100.0f, 100.0f, 356.0f, 324.0f, 0.0f, 0.0f, 1.0f,
                  (float)RSX2D_FRAME_H / (float)RSX2D_TARGET_H,
                  1.0f, 1.0f, 1.0f, 1.0f, &sTargetTex, 0, 0, w, h);
    } else {
        draw_quad((float)rx, (float)ry, (float)(rx + rw), (float)(ry + rh),
                  0.0f, 0.0f, 1.0f, (float)RSX2D_FRAME_H / (float)RSX2D_TARGET_H,
                  1.0f, 1.0f, 1.0f, 1.0f, &sTargetTex, 0, 0, w, h);
    }
    flush_run();
    if (Port_Ps3VideoTestWantsFrame()) {
        static int sLoggedRect;
        uint32_t cx = rx + rw / 2, cy = ry + rh / 2;

        /* The blocking finish waits until the RSX has executed every command so far, so the
           PPU's read of local memory is the finished picture. (WaitForIdle only queues it.) */
        Port_Ps3VideoFinish();
        Port_Ps3VideoTestDump("t", (const uint32_t *)sTarget, RSX2D_W, RSX2D_FRAME_H, RSX2D_W);
        Port_Ps3VideoTestDump("s", display, w, h, pitch / 4);
        fprintf(stderr, "bt3: rsx2d: target %08x %08x %08x disp %08x %08x %08x\n",
                ((const uint32_t *)sTarget)[0],
                ((const uint32_t *)sTarget)[3],
                ((const uint32_t *)sTarget)[10 * RSX2D_W + 10],
                display[0],
                display[(size_t)200 * (pitch / 4) + 200],
                display[(size_t)cy * (pitch / 4) + cx]);
        if (!sLoggedRect) {
            sLoggedRect = 1;
            fprintf(stderr, "bt3: rsx2d: display off=%x pitch=%u %ux%u rect %u,%u %ux%u\n",
                    offset, pitch, w, h, rx, ry, rw, rh);
        }
        fflush(stderr);
    }
    probe_finish("present", frame);
    Port_Ps3VideoEndRsx();
    return 1;
}

/* test_video_trace: follow the first frames through the backend / present path in bt3log. */
static int rsx2d_trace_on(void) {
    static int on = -1;

    if (on < 0) {
        extern int Port_Setting(const char *name, int def);

        on = Port_Setting("test_video_trace", 0) != 0;
    }
    return on;
}

/* The per-window texture/draw stats and the slow-draw lines are development output: on a console
   every line is a synchronous HDD write, so test_perf_log=1 enables them for a profiling run. */
static int rsx2d_perf_log_on(void) {
    static int on = -1;

    if (on < 0) {
        extern int Port_Setting(const char *name, int def);

        on = Port_Setting("test_perf_log", 0) != 0;
    }
    return on;
}

/* Bring-up trace timing: the delta since the previous marker says which stage of the frame
   blocks. A frame's list starts at "begin": "wait done" covers the flip wait and the command
   ring restart, "end" covers the game's draws, and the next "begin" covers the present. */
static uint64_t sTraceMarkTb;

static uint64_t rsx2d_timebase(void) {
    uint32_t hi, lo;

    __asm__ __volatile__("mftbu %0; mftb %1" : "=r"(hi), "=r"(lo));
    return ((uint64_t)hi << 32) | lo;
}

static unsigned rsx2d_elapsed_ms(uint64_t from, uint64_t to) {
    uint64_t freq = sysGetTimebaseFrequency();

    return (freq != 0 && to > from) ? (unsigned)((to - from) * 1000u / freq) : 0u;
}

/* Temporary N1 diagnosis: the expansion cost is well under a millisecond per texture. */
static unsigned rsx2d_elapsed_us(uint64_t from, uint64_t to) {
    static uint64_t freq;

    if (freq == 0) {
        freq = sysGetTimebaseFrequency();
    }
    return (freq != 0 && to > from) ? (unsigned)((to - from) * 1000000u / freq) : 0u;
}

/* test_finish_probe: block after a stage so the first multi-second stall names the stage
   that stopped the RSX. Fast after the draws and slow after the present quad points at the
   quad; fast after both points at the flip; slow after the draws points at the game draw
   stream. The first probe that stalls absorbs the watchdog, so read them in order. */
static int probe_finish(const char *what, unsigned frame) {
    static int enabled = -1;
    uint64_t t0, t1;

    if (enabled < 0) {
        extern int Port_Setting(const char *name, int def);

        enabled = Port_Setting("test_finish_probe", 0) != 0;
    }
    if (!enabled || frame > 20) {
        return 0;
    }
    t0 = rsx2d_timebase();
    Port_Ps3VideoFinish();
    t1 = rsx2d_timebase();
    fprintf(stderr, "bt3: rsx2d: probe %s frame=%u +%ums\n", what, frame,
            rsx2d_elapsed_ms(t0, t1));
    fflush(stderr);
    return 1;
}

static void rsx2d_trace_mark(const char *what, unsigned frame) {
    uint64_t now;

    if (!rsx2d_trace_on() || frame > 200) {
        return;
    }
    now = rsx2d_timebase();
    fprintf(stderr, "bt3: rsx2d: frame %u %s +%ums\n", frame, what,
            sTraceMarkTb != 0 ? rsx2d_elapsed_ms(sTraceMarkTb, now) : 0u);
    sTraceMarkTb = now;
    fflush(stderr);
}

/* A claimed draw that takes long enough to notice: split the texture/palette work
   (draw_state, which may upload into RSX memory) from the command writing (submit). */
static void rsx2d_log_slow_draw(const char *what, unsigned frame, uint64_t t0,
                                uint64_t tState, const Rsx2dDraw *d, uint32_t verts) {
    uint64_t now = rsx2d_timebase();
    unsigned total = rsx2d_elapsed_ms(t0, now);

    if (!rsx2d_perf_log_on() || total < 50) {
        return;
    }
    fprintf(stderr, "bt3: rsx2d: slow %s frame=%u total=%ums state=%ums submit=%ums "
                    "tex=%d mode=%d %ux%u scissor=%u,%u %ux%u verts=%u empty=%d\n",
            what, frame, total, rsx2d_elapsed_ms(t0, tState),
            rsx2d_elapsed_ms(tState, now), d->textured, d->mode, d->tw, d->th,
            d->sx, d->sy, d->sw, d->sh, verts, d->empty);
    fflush(stderr);
}

static void rsx2d_frame_begin_inner(unsigned frame) {
    if (!sReady) {
        return;
    }
    flush_run();
    rsx2d_trace_mark("begin", frame);
    if (!sFrameOpen) {
        int clearTarget = 0;

        sFrameOpen = 1;
        sTexFrame = frame;
        /* The previous frame's flip is done here, so the RSX has consumed its draws: the
           vertex ring and the texture cache can be reused without a mid-frame finish. */
        {
            uint64_t w0 = rsx2d_timebase();

            Port_Ps3VideoWaitFlip();
            sProfWaitNs += rsx2d_timebase() - w0;
        }
        rsx2d_trace_mark("wait done", frame);
        sVertCount = 0;
        if (sTexReset) {
            uint32_t i;

            for (i = 0; i < RSX2D_TEX_SLOTS; i++) {
                sTexSlots[i].valid = 0;
            }
            sTexReset = 0;
            clearTarget = 1;
            fprintf(stderr, "bt3: rsx2d: texture cache reset at frame %u\n", frame);
            fflush(stderr);
        }
        if (sMode >= 3) {
            gcmSurface sf;

            /* run_chain brackets every GS list, but a game frame may be several lists and
               only its last one ends the frame: the first list of the frame resets the tally
               and the target keeps what the earlier lists drew. The software present (or the
               movie path) leaves the RSX drawing at the display surface, so point it back at
               the menu target before the first list. */
            sClaimed = 0;
            sRefused = 0;
            surface_desc(&sf, sTargetOff, RSX2D_W * 4, RSX2D_W, RSX2D_TARGET_H, GCM_SURFACE_A8R8G8B8);
            begin_pass(RSX2D_W, RSX2D_FRAME_H);
            if (clearTarget) {
                /* A refused frame may have drawn only part of its picture; start the next
                   presented frame from the same clean target as init. */
                rsxSetClearColor(sCtx, 0xFF000000);
                rsxClearSurface(sCtx, GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A);
            }
            return;
        }
    }
    if (sMode >= 3) {
        return;
    }
    draw_test_pattern();
}

/* Temporary phase timing: how much of the measured walk is the flip wait and the pass setup. */
static void rsx2d_frame_begin(unsigned frame) {
    uint64_t b0 = rsx2d_timebase();

    rsx2d_frame_begin_inner(frame);
    sProfBeginNs += rsx2d_timebase() - b0;
}

static void rsx2d_frame_end(unsigned frame) {
    if (!sReady) {
        return;
    }
    flush_run();
    rsx2d_trace_mark("end", frame);
    if (sMode < 3) {
        gGs2dFrameClaimed = 0;
    }
    if (sMode >= 3) {
        static unsigned sLastClaimed, sLastRefused;
        static int sLogged;

        if (sClaimed != sLastClaimed || sRefused != sLastRefused) {
            if (rsx2d_perf_log_on()) {
                fprintf(stderr, "bt3: rsx2d: menu frame %u: claimed %u refused %u%s\n",
                        frame, sClaimed, sRefused,
                        (sClaimed > 0 && sRefused == 0) ? " (presenting)" : " (software presents)");
                fflush(stderr);
            }
            sLastClaimed = sClaimed;
            sLastRefused = sRefused;
            sLogged = 1;
        } else if (!sLogged) {
            sLogged = 1;
        }
        /* N2's gate: only a frame that was a menu (hundreds of 2D draws) and had no refusals lets the
           next frame's uploads defer their mirror writes to the native path. */
        gGs2dFrameClaimed = (sClaimed >= 100u && sRefused == 0) ? 1 : 0;
        if (rsx2d_perf_log_on() && (frame % 60u) == 0u) {
            fprintf(stderr, "bt3: rsx2d: tex frame=%u hit=%u expand=%u extexels=%u exus=%u "
                            "mpal=%u mtexa=%u mmap=%u mser=%u oreuse=%u obusy=%u onew=%u chit=%u uvo=%u claimed=%u runs=%u "
                            "bw=%uus be=%uus st=%uus sb=%uus\n",
                    frame, sTexHits, sTexExpands, sTexExpandTexels, sTexExpandUs,
                    sTexMissPal, sTexMissTexa, sTexMissMap, sTexMissSerial,
                    sTexOwnerReuse, sTexOwnerBusy, sTexOwnerNew, sTexContentHits, sUVOut,
                    sClaimed, sDrawRuns,
                    (unsigned)(sProfBeginNs / 60u / 1000u), (unsigned)(sProfWaitNs / 60u / 1000u),
                    (unsigned)(sProfStateNs / 60u / 1000u), (unsigned)(sProfSubmitNs / 60u / 1000u));
            fflush(stderr);
        }
        if ((frame % 60u) == 0u) {
            sTexHits = sTexExpands = 0;
            sDrawRuns = 0;
            sUVOut = 0;
            sTexExpandTexels = sTexExpandUs = sTexMissPal = 0;
            sTexMissTexa = sTexMissMap = sTexMissSerial = 0;
            sTexOwnerReuse = sTexOwnerBusy = sTexOwnerNew = sTexContentHits = 0;
            sProfBeginNs = sProfWaitNs = sProfStateNs = sProfSubmitNs = 0;
        }
        if (sShadow) {
            /* Parity runs: the software path still draws and presents this frame, and the
               target is dumped next to it so the two pictures can be compared. A positive
               test_target_frame narrows the dumps to one menu frame for a quick look. */
            static int sTargetFrame = -2;

            if (sTargetFrame == -2) {
                extern int Port_Setting(const char *name, int def);

                sTargetFrame = Port_Setting("test_target_frame", 0);
            }
            if (sClaimed > 0 && (sTargetFrame <= 0 || frame == (unsigned)sTargetFrame)) {
                Port_Ps3VideoFinish();
                Port_Ps3VideoTestDump("t", (const uint32_t *)sTarget, RSX2D_W, RSX2D_FRAME_H, RSX2D_W);
            }
            sFrameOpen = 0;
            return;
        }
        if (rsx2d_skipdraw()) {
            /* Present the cleared target anyway: no game draws were queued, so a slow
               frame here is the present quad / flip / finish path alone. */
            sClaimed = 1;
            sRefused = 0;
        }
        if (sClaimed == 0 || sRefused != 0) {
            sFrameOpen = 0;
            return;
        }
    }
    probe_finish("draws", frame);
    gGs2dPresented = present(frame);
    sFrameOpen = 0;
}

static Gs2dBackend sBackend = {
    "rsx2d",
    NULL,
    NULL,
    rsx2d_frame_begin,
    rsx2d_frame_end,
    rsx2d_point,
    rsx2d_line,
    rsx2d_triangle,
    rsx2d_sprite
};

static int rsx2d_init(void) {
    uint32_t i;
    uint32_t *check;
    gcmSurface sf;

    sCtx = Port_Ps3VideoContext();
    if (sCtx == NULL) {
        fprintf(stderr, "bt3: rsx2d: no RSX context\n");
        return 0;
    }

    sVerts = (Rsx2dVertex *)rsxMemalign(128, sizeof(Rsx2dVertex) * RSX2D_MAX_VERTS);
    sTarget = rsxMemalign(128, RSX2D_W * RSX2D_TARGET_H * 4);
    sDepth = rsxMemalign(128, 1920u * 1080u * 2u); /* covers the largest display pass */
    sWhite = rsxMemalign(128, 16);
    sCheck = rsxMemalign(128, 64 * 64 * 4);
    sTexSlots = (Rsx2dTexSlot *)calloc(RSX2D_TEX_SLOTS, sizeof(Rsx2dTexSlot));
    sTexPool = (uint8_t *)rsxMemalign(128, RSX2D_TEX_POOL_SIZE);
    if (sVerts == NULL || sTarget == NULL || sDepth == NULL ||
        sWhite == NULL || sCheck == NULL || sTexSlots == NULL || sTexPool == NULL) {
        fprintf(stderr, "bt3: rsx2d: local memory allocation failed\n");
        return 0;
    }
    if (rsxAddressToOffset(sVerts, &sVertOff) != 0 ||
        rsxAddressToOffset(sTarget, &sTargetOff) != 0 ||
        rsxAddressToOffset(sDepth, &sDepthOff) != 0 ||
        rsxAddressToOffset(sWhite, &sWhiteOff) != 0 ||
        rsxAddressToOffset(sCheck, &sCheckOff) != 0 ||
        rsxAddressToOffset(sTexPool, &sTexPoolOff) != 0) {
        fprintf(stderr, "bt3: rsx2d: address-to-offset failed\n");
        return 0;
    }

    *(uint32_t *)sWhite = 0xFFFFFFFFu;
    check = (uint32_t *)sCheck;
    for (i = 0; i < 64u * 64u; i++) {
        uint32_t x = i & 63u, y = i >> 6;
        uint32_t c = (((x >> 4) ^ (y >> 4)) & 1u) ? 0xFFFFFFFFu : 0xFF202020u;

        if (x < 16u && y < 16u) {
            c = 0xFFFF0000u; /* A,R,G,B: red top-left corner */
        } else if (x >= 48u && y < 16u) {
            c = 0xFF00FF00u; /* green top-right */
        } else if (x < 16u && y >= 48u) {
            c = 0xFF0000FFu; /* blue bottom-left */
        }
        check[i] = c;
    }
    /* Solid primitives sample this 2x2 white block at the bottom of the atlas. Their UV
       is its centre, so the sample is white under nearest or bilinear filtering. */
    {
        uint32_t *wp = (uint32_t *)(void *)sTexPool;

        wp[RSX2D_WHITE_Y * RSX2D_ATLAS_W + RSX2D_WHITE_X] = 0xFFFFFFFFu;
        wp[RSX2D_WHITE_Y * RSX2D_ATLAS_W + RSX2D_WHITE_X + 1u] = 0xFFFFFFFFu;
        wp[(RSX2D_WHITE_Y + 1u) * RSX2D_ATLAS_W + RSX2D_WHITE_X] = 0xFFFFFFFFu;
        wp[(RSX2D_WHITE_Y + 1u) * RSX2D_ATLAS_W + RSX2D_WHITE_X + 1u] = 0xFFFFFFFFu;
    }

    Rsx_TextureDesc(&sWhiteTex, sWhiteOff, 1, 1, GCM_TEXTURE_FORMAT_A8R8G8B8);
    Rsx_TextureDesc(&sCheckTex, sCheckOff, 64, 64, GCM_TEXTURE_FORMAT_A8R8G8B8);
    Rsx_TextureDesc(&sTargetTex, sTargetOff, RSX2D_W, RSX2D_TARGET_H, GCM_TEXTURE_FORMAT_A8R8G8B8);
    for (i = 0; i < RSX2D_ATLAS_PAGES; i++) {
        Rsx_TextureDesc(&sAtlasTex[i], sTexPoolOff + i * RSX2D_ATLAS_BYTES,
                     RSX2D_ATLAS_W, RSX2D_ATLAS_H, GCM_TEXTURE_FORMAT_A8R8G8B8);
    }

    sVpo = (rsxVertexProgram *)menu2d_vpo;
    sFpo = (rsxFragmentProgram *)menu2d_fpo;
    rsxVertexProgramGetUCode(sVpo, &sVpUcode, &sVpSize);
    rsxFragmentProgramGetUCode(sFpo, &sFpUcode, &sFpSize);
    sFpBuffer = rsxMemalign(64, sFpSize);
    if (sFpBuffer == NULL) {
        fprintf(stderr, "bt3: rsx2d: fragment program allocation failed\n");
        return 0;
    }
    memcpy(sFpBuffer, sFpUcode, sFpSize);
    if (rsxAddressToOffset(sFpBuffer, &sFpOffset) != 0) {
        fprintf(stderr, "bt3: rsx2d: fragment program address failed\n");
        return 0;
    }

    sXform = rsxVertexProgramGetConst(sVpo, "xform");
    {
        rsxProgramAttrib *pos = rsxVertexProgramGetAttrib(sVpo, "in_pos");
        rsxProgramAttrib *uv = rsxVertexProgramGetAttrib(sVpo, "in_uv");
        rsxProgramAttrib *col = rsxVertexProgramGetAttrib(sVpo, "in_col");
        rsxProgramAttrib *info = rsxVertexProgramGetAttrib(sVpo, "in_info");

        if (sXform == NULL || pos == NULL || uv == NULL || col == NULL || info == NULL) {
            fprintf(stderr, "bt3: rsx2d: shader interface missing\n");
            return 0;
        }
        sAttrPos = (uint8_t)pos->index;
        sAttrUv = (uint8_t)uv->index;
        sAttrCol = (uint8_t)col->index;
        sAttrInfo = (uint8_t)info->index;
    }

    fprintf(stderr, "bt3: rsx2d: verts=%p/%x target=%p/%x depth=%p/%x white=%p/%x check=%p/%x "
                    "texpool=%p/%x\n",
            sVerts, sVertOff, sTarget, sTargetOff, sDepth, sDepthOff,
            sWhite, sWhiteOff, sCheck, sCheckOff, sTexPool, sTexPoolOff);

    /* A clean target, so the first present does not sample uninitialised memory. */
    surface_desc(&sf, sTargetOff, RSX2D_W * 4, RSX2D_W, RSX2D_TARGET_H, GCM_SURFACE_A8R8G8B8);
    rsxSetClearColor(sCtx, 0xFF000000);
    rsxClearSurface(sCtx, GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A);
    Port_Ps3VideoFinish(); /* blocking, so the first frame starts from a finished target */

    sReady = 1;
    fprintf(stderr, "bt3: rsx2d: target 512x%d, vpo %u bytes, fpo %u bytes, attrs %u/%u/%u/%u\n",
            RSX2D_TARGET_H, (unsigned)sVpSize, (unsigned)sFpSize,
            (unsigned)sAttrPos, (unsigned)sAttrUv, (unsigned)sAttrCol, (unsigned)sAttrInfo);
    return 1;
}

void Gs_Rsx2dInit(void) {
    extern int Port_Setting(const char *name, int def);

    sMode = Port_Setting("test_rsx2d", 0);
    if (sMode <= 0) {
        return;
    }
    sShadow = Port_Setting("test_rsx2d_shadow", 0);
    if (!rsx2d_init()) {
        fprintf(stderr, "bt3: rsx2d: init failed; the software path stays in charge\n");
        return;
    }
    gGs2d = &sBackend;
    fprintf(stderr, "bt3: rsx2d: backend installed (mode %d)\n", sMode);
}
