/*
 * The SPU side of the menu texture expansion.
 *
 * The menus hand the backend 8-bit palette indices (8- or 4-bit, sometimes through the composed
 * PSMT32-write / PSMT8-read map). The RSX has no paletted textures, so a texture has to become
 * A8R8G8B8 before it is sampled. That conversion is 2-9 MB a frame and used to run on the PPE.
 *
 * One SPU thread runs this program; each thread takes every Nth job of the frame's batch. The
 * source picture (up to 176 KB) is held in local store, the map and the destination stream through
 * bands. The destination is the RSX-visible texture pool in main memory, so the RSX sees exactly
 * the words the PPU used to write, and hardware bilinear filtering is unchanged.
 *
 * Protocol: the PPU fills an array of 64-byte jobs, then writes the job count to the thread's
 * inbound mailbox. The thread processes its share, then DMAs its sequence number into its own
 * 16-byte slot of the done array with a fence, so the PPU knows every texture write landed.
 */
#include <stdint.h>
#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include "spu_expand.h"

#define LS_SRC 0x00000u
#define LS_MAP 0x2C000u
#define LS_DST 0x30000u
#define LS_PAL 0x34000u
#define LS_LUT 0x34400u
#define LS_JOB 0x34800u
#define LS_DONE 0x348C0u

#define SRC_LIMIT 0x2C000u      /* the whole source picture must fit below the map buffer */
#define BAND_BYTES 0x4000u      /* one band of map and of destination, 16 KB */

#define TAG_JOB 1u
#define TAG_PAL 2u
#define TAG_SRC 3u
#define TAG_MAP 4u
#define TAG_DST 5u
#define TAG_DONE 6u

static void wait_tag(uint32_t tag) {
    mfc_write_tag_mask(1u << tag);
    mfc_read_tag_status_all();
}

static void dma_get(uint32_t ls, uint32_t ea, uint32_t size, uint32_t tag) {
    mfc_get((void *)(uintptr_t)ls, (uint64_t)ea, size, tag, 0, 0);
    wait_tag(tag);
}

static void dma_put(uint32_t ls, uint32_t ea, uint32_t size, uint32_t tag) {
    mfc_put((const void *)(uintptr_t)ls, (uint64_t)ea, size, tag, 0, 0);
    wait_tag(tag);
}

static uint32_t expand_texel(uint32_t c) {
    uint32_t a = c >> 24;
    uint32_t r = c & 0xFFu, g = (c >> 8) & 0xFFu, b = (c >> 16) & 0xFFu;

    if (a >= 0x80u) {
        a = 0xFFu;
    } else {
        a *= 2u;
    }
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static void expand_job(const SpuExpandJob *job) {
    uint32_t w = job->w, h = job->h, pitch = job->pitch;
    uint32_t flags = job->flags;
    uint32_t pal_ofs, src_ofs, src_bytes, total, done, chunk, rows, y;
    uint32_t *lut;
    uint8_t *src;

    if (w == 0u || h == 0u || pitch < w * 4u || w * 4u > BAND_BYTES || pitch > BAND_BYTES) {
        return;
    }
    if (job->pal == 0u || job->src == 0u || job->dst == 0u) {
        return;
    }
    /* Palette: the PalSlot array is a multiple of 4, so aligning the transfer down keeps every
       palette word inside the 16-byte overread. */
    pal_ofs = job->pal & 15u;
    dma_get(LS_PAL, job->pal & ~15u, 1024u + 16u, TAG_PAL);
    {
        const uint32_t *pal = (const uint32_t *)(uintptr_t)(LS_PAL + pal_ofs);

        lut = (uint32_t *)(uintptr_t)LS_LUT;
        for (done = 0; done < 256u; done++) {
            lut[done] = expand_texel(pal[done]);
        }
    }
    /* Source: the map case reads the linear 32-bit picture the game uploaded; the direct case
       reads the upload's index bytes or the decoded index buffer. */
    if (flags & SPU_EXPAND_MAP) {
        src_bytes = job->src_w * job->src_h * 4u;
    } else {
        uint32_t row = (flags & SPU_EXPAND_SRC4) ? ((job->src_w + 1u) / 2u) : job->src_w;

        src_bytes = row * job->src_h;
    }
    src_ofs = job->src & 15u;
    if (src_bytes == 0u || src_bytes + src_ofs > SRC_LIMIT) {
        return;
    }
    total = (src_bytes + src_ofs + 15u) & ~15u;
    for (done = 0; done < total; done += chunk) {
        chunk = total - done;
        if (chunk > 16384u) {
            chunk = 16384u;
        }
        dma_get(LS_SRC + done, (job->src & ~15u) + done, chunk, TAG_SRC);
    }
    src = (uint8_t *)(uintptr_t)(LS_SRC + src_ofs);
    rows = BAND_BYTES / (w * 4u);
    if (rows > BAND_BYTES / pitch) {
        rows = BAND_BYTES / pitch;
    }
    if (rows > h) {
        rows = h;
    }
    if (rows == 0u) {
        return;
    }

    if (flags & SPU_EXPAND_MAP) {
        uint32_t map_row = w * 4u;

        for (y = 0; y < h; y += rows) {
            uint32_t band = h - y;
            uint32_t at, map_ofs, map_bytes;
            uint32_t *map;
            uint32_t yy, x;

            if (band > rows) {
                band = rows;
            }
            at = y * map_row;
            map_ofs = (job->map + at) & 15u;
            map_bytes = band * map_row;
            dma_get(LS_MAP, (job->map + at) & ~15u, (map_bytes + map_ofs + 15u) & ~15u, TAG_MAP);
            map = (uint32_t *)(uintptr_t)(LS_MAP + map_ofs);
            for (yy = 0; yy < band; yy++) {
                uint32_t *d = (uint32_t *)(uintptr_t)(LS_DST + yy * pitch);
                const uint32_t *m = map + yy * w;

                if (flags & SPU_EXPAND_SRC4) {
                    for (x = 0; x < w; x++) {
                        uint32_t e = m[x];
                        uint32_t b = src[e >> 1];

                        d[x] = lut[(e & 1u) ? (b >> 4) : (b & 15u)];
                    }
                } else {
                    for (x = 0; x < w; x++) {
                        d[x] = lut[src[m[x] >> 1]];
                    }
                }
            }
            dma_put(LS_DST, job->dst + y * pitch, band * pitch, TAG_DST);
        }
    } else {
        uint32_t src_row = (flags & SPU_EXPAND_SRC4) ? ((job->src_w + 1u) / 2u) : job->src_w;

        for (y = 0; y < h; y += rows) {
            uint32_t band = h - y;
            uint32_t yy, x;

            if (band > rows) {
                band = rows;
            }
            for (yy = 0; yy < band; yy++) {
                uint32_t *d = (uint32_t *)(uintptr_t)(LS_DST + yy * pitch);
                const uint8_t *s = src + (y + yy) * src_row;

                if (flags & SPU_EXPAND_SRC4) {
                    for (x = 0; x < w; x += 2u) {
                        uint32_t b = s[x >> 1];

                        d[x] = lut[b & 15u];
                        if (x + 1u < w) {
                            d[x + 1u] = lut[b >> 4];
                        }
                    }
                } else if (flags & SPU_EXPAND_MASK16) {
                    for (x = 0; x < w; x++) {
                        d[x] = lut[s[x] & 15u];
                    }
                } else {
                    for (x = 0; x < w; x++) {
                        d[x] = lut[s[x]];
                    }
                }
            }
            dma_put(LS_DST, job->dst + y * pitch, band * pitch, TAG_DST);
        }
    }
}

int main(uint64_t job_ea, uint64_t spe, uint64_t done_ea) {
    uint32_t base = (uint32_t)job_ea;
    uint32_t id = (uint32_t)spe;
    uint32_t done_addr = (uint32_t)done_ea;
    uint64_t seq = 0;

    for (;;) {
        uint32_t count = spu_readch(SPU_RdInMbox);
        uint32_t i;

        if (count == 0xFFFFFFFFu) {
            break;
        }
        for (i = id; i < count; i += SPU_EXPAND_NSPE) {
            dma_get(LS_JOB, base + i * SPU_EXPAND_JOB_SIZE, SPU_EXPAND_JOB_SIZE, TAG_JOB);
            expand_job((const SpuExpandJob *)(uintptr_t)LS_JOB);
        }
        seq++;
        *(uint64_t *)(uintptr_t)LS_DONE = seq;
        /* Fenced, so every destination band written above is in main memory before the PPU sees
           the sequence number and lets the RSX run. */
        mfc_putf((const void *)(uintptr_t)LS_DONE, (uint64_t)done_addr, 16u, TAG_DONE, 0, 0);
        wait_tag(TAG_DONE);
    }
    return 0;
}
