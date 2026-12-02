/*
 * The 2D drawing seam between the GS front end and an accelerated backend.
 *
 * The software rasteriser in gs_core.c stays the reference and the fallback. A backend's draw
 * callback returns 1 when it drew the primitive itself, and 0 when the reference should draw it
 * (an unsupported state, a target that is not the display buffer, a re-run frame, ...). The
 * callbacks read the GS state from gGs, exactly as the reference paths do; the decoded fields
 * (gGs.framed, gGs.tex0d, ...) are the ones the fast paths use.
 *
 * Phase 1 only defines the seam: gGs2d is NULL and every primitive takes the reference path.
 * The RSX backend (Phase 2) installs itself here and can take the menu primitives while leaving
 * everything else to the software renderer.
 */
#ifndef GS_2D_H
#define GS_2D_H
#include "gs_internal.h"

typedef struct Gs2dBackend {
    const char *name;
    int (*init)(void);
    void (*shutdown)(void);
    void (*frame_begin)(unsigned frame);
    void (*frame_end)(unsigned frame);
    int (*point)(int ctx, const GsVertex *v);
    int (*line)(int ctx, const GsVertex *a, const GsVertex *b);
    int (*triangle)(int ctx, const GsVertex *a, const GsVertex *b, const GsVertex *c);
    int (*sprite)(int ctx, const GsVertex *a, const GsVertex *b);
} Gs2dBackend;

extern Gs2dBackend *gGs2d; /* NULL: the software reference draws everything */

/* Set by the RSX backend's frame_end when every draw of the frame was claimed and none was refused;
   reset when the next frame begins. gs_core.c uses it to skip mirror writes for uploads the native
   path already owns (N2). */
extern int gGs2dFrameClaimed;

/* The decoded texture the current GS state draws from. Filled from the software fast path's cache
   (gs_core.c, fasttex_get): the palette indices and the RGBA palette words the reference samples.
   The backend uploads these to its own texture memory; they stay valid until the next call. */
typedef struct Gs2dTexture {
    const uint8_t *idx;
    const uint32_t *pal; /* R | G << 8 | B << 16 | A << 24, as Gs_Expand returns them */
    uint32_t width, height;
    uint32_t twlog;
    uint32_t psm;     /* 0x13 = 8-bit indices, 0x14 = 4-bit indices (already expanded to bytes) */
    uint32_t tbw;     /* the texture's buffer pitch; the cross-format map depends on it */
    uint32_t serial;  /* the decode's number: changes when the indices change */
    /* The upload source's content hash, 0 when it is not known. The expanded texture only changes
       when these bytes do, so a slot may be reused across uploads that write the same picture to a
       different (or reused) GS block. Several static pictures take turns in one scratch block; this
       is what keeps their expansions alive. */
    uint64_t content;
    uint64_t pal_gen; /* the palette pages' content */
    uint64_t texa;    /* the TEXA register the palette was expanded with */
    int opaque, alpha_hi, alpha_none;
    /* N1: when non-NULL the indices come straight from the game's upload source, linear and
       row-major with `src_w` texels per row (the GS swizzles only its own copy). `idx` is then
       unused. `src_psm` is 0x13 (one byte per texel) or 0x14 (two texels per byte, low nibble
       first). The source stays valid while the game's resource memory does; the upload records
       in gs_core.c only point at it while the upload that wrote the texture's pages is still the
       last writer of all of them. */
    const uint8_t *src;
    uint32_t src_w, src_h, src_psm;
    /* Cross-format sources (the menus upload an 8-/4-bit texture as a 32-bit picture): one entry
       per texel, `source byte offset << 1 | (high nibble)`. When non-NULL, `src` is the upload's
       image and this map says which of its bytes each texel reads. `map_id` identifies the map's
       layout; the backend caches its expansion by that id, so reusing a freed map's memory cannot
       make an expansion look current. 0 means no map. */
    const uint32_t *map;
    uint32_t map_id;
} Gs2dTexture;

/* Decodes the current state through the reference's cache. Returns 1 when the state is one the
   cache samples (an 8- or 4-bit paletted texture with a 32-bit palette), 0 otherwise. */
int Gs_2dTexture(int ctx, Gs2dTexture *out);

/* Set by the backend's frame_end when it has already put this frame on screen and
   flipped, so gs_core.c must not present the software frame as well. */
extern int gGs2dPresented;

/* Installs the RSX 2D backend when test_rsx2d is enabled (called after video init). */
void Gs_Rsx2dInit(void);

#endif
