/*
 * PPU side of the SPE palette expansion.
 *
 * The backend describes each expansion as a 64-byte job. Jobs for a frame accumulate in a main
 * memory array; at the end of the frame the driver signals the six SPU threads, then waits until
 * every destination band has been fenced into the texture pool. The wait happens before the RSX
 * flips, and the frame's command buffer is not submitted before that, so the RSX never samples a
 * half-written texture.
 *
 * If the SPUs cannot be started, or a batch does not finish in time, the same job list is expanded
 * on the PPE with the old loop, so a failure costs speed, not correctness.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/spu.h>
#include <sys/systime.h>
#include "spu_expand.h"
#include "spu_expand_bin.h"

#define SPU_EXPAND_MAX_JOBS 256
#define SPU_EXPAND_TIMEOUT_US 250000u

extern int Port_Setting(const char *name, int def);

static SpuExpandJob sJobs[SPU_EXPAND_MAX_JOBS] __attribute__((aligned(128)));
static volatile uint64_t sDone[SPU_EXPAND_NSPE][16] __attribute__((aligned(128)));
static sys_spu_group_t sGroup;
static sys_spu_thread_t sThread[SPU_EXPAND_NSPE];
static sysSpuImage sImage;
static unsigned sJobCount;
static uint64_t sBatch;
static int sState; /* 0 not tried, 1 running, -1 failed/disabled */
static int sCompare; /* test_spu_expand=2: compare each expansion against the PPE loop */
static int sCompared;
static uint8_t *sCompareBuf;
static unsigned sDbgJobs;
static unsigned sDbgMaxWaitUs;

static uint64_t tb_now(void) {
    uint32_t hi, lo;

    __asm__ __volatile__("mftbu %0; mftb %1" : "=r"(hi), "=r"(lo));
    return ((uint64_t)hi << 32) | lo;
}

static unsigned tb_elapsed_us(uint64_t from, uint64_t to) {
    static uint64_t freq;

    if (freq == 0) {
        freq = sysGetTimebaseFrequency();
    }
    return (freq != 0 && to > from) ? (unsigned)((to - from) * 1000000u / freq) : 0u;
}

static void ppu_sync(void) {
    __asm__ __volatile__("sync" ::: "memory");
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

/* The PPE reference expansion, also the failure fallback. It reads the job exactly like the SPU
   program; `tight` writes rows without the pool pitch (the comparison buffer). */
static void cpu_expand(const SpuExpandJob *job, uint8_t *tight) {
    uint32_t w = job->w, h = job->h, flags = job->flags, x, y;
    uint32_t lut[256];
    const uint32_t *pal = (const uint32_t *)(uintptr_t)job->pal;
    const uint8_t *src = (const uint8_t *)(uintptr_t)job->src;
    const uint32_t *map = (const uint32_t *)(uintptr_t)job->map;
    uint8_t *base = tight != NULL ? tight : (uint8_t *)(uintptr_t)job->dst;
    uint32_t pitch = tight != NULL ? w * 4u : job->pitch;

    if (w == 0u || h == 0u || pal == NULL || src == NULL) {
        return;
    }
    for (x = 0; x < 256u; x++) {
        lut[x] = expand_texel(pal[x]);
    }
    for (y = 0; y < h; y++) {
        uint32_t *d = (uint32_t *)(void *)(base + (size_t)y * pitch);

        if (flags & SPU_EXPAND_MAP) {
            const uint32_t *m = map + (size_t)y * w;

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
        } else {
            uint32_t row = (flags & SPU_EXPAND_SRC4) ? ((job->src_w + 1u) / 2u) : job->src_w;
            const uint8_t *s = src + (size_t)y * row;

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
    }
}

int SpuExpandInit(void) {
    sysSpuThreadGroupAttribute gattr;
    sysSpuThreadAttribute tattr;
    sysSpuThreadArgument args;
    uint32_t i;
    int mode, ret;

    if (sState != 0) {
        return sState > 0;
    }
    mode = Port_Setting("test_spu_expand", 0);
    if (mode <= 0) {
        sState = -1;
        return 0;
    }
    sCompare = mode >= 2;
    if (sCompare) {
        sCompareBuf = (uint8_t *)memalign(128, 512u * 512u * 4u);
        if (sCompareBuf == NULL) {
            sCompare = 0;
        }
    }
    ret = sysSpuInitialize(SPU_EXPAND_NSPE, 0);
    if (ret != 0) {
        fprintf(stderr, "bt3: spu: sysSpuInitialize returned 0x%x (continuing)\n", (unsigned)ret);
    }
    ret = sysSpuImageImport(&sImage, spu_expand_elf, SPU_IMAGE_TYPE_USER);
    if (ret != 0) {
        fprintf(stderr, "bt3: spu: image import failed 0x%x (%u bytes)\n", (unsigned)ret,
                (unsigned)SPU_EXPAND_ELF_SIZE);
        sState = -1;
        return 0;
    }
    sysSpuThreadGroupAttributeInitialize(gattr);
    sysSpuThreadGroupAttributeName(gattr, "bt3menu");
    ret = sysSpuThreadGroupCreate(&sGroup, SPU_EXPAND_NSPE, 100, &gattr);
    if (ret != 0) {
        fprintf(stderr, "bt3: spu: group create failed 0x%x\n", (unsigned)ret);
        sState = -1;
        return 0;
    }
    for (i = 0; i < SPU_EXPAND_NSPE; i++) {
        sysSpuThreadAttributeInitialize(tattr);
        sysSpuThreadArgumentInitialize(args);
        args.arg0 = (u64)(uintptr_t)sJobs;
        args.arg1 = (u64)i;
        args.arg2 = (u64)(uintptr_t)&sDone[i][0];
        ret = sysSpuThreadInitialize(&sThread[i], sGroup, i, &sImage, &tattr, &args);
        if (ret != 0) {
            fprintf(stderr, "bt3: spu: thread %u init failed 0x%x\n", i, (unsigned)ret);
            sysSpuThreadGroupDestroy(sGroup);
            sState = -1;
            return 0;
        }
    }
    ppu_sync();
    ret = sysSpuThreadGroupStart(sGroup);
    if (ret != 0) {
        fprintf(stderr, "bt3: spu: group start failed 0x%x\n", (unsigned)ret);
        sysSpuThreadGroupDestroy(sGroup);
        sState = -1;
        return 0;
    }
    sState = 1;
    fprintf(stderr, "bt3: spu: %u expand threads running (%u-byte image, compare=%d)\n",
            SPU_EXPAND_NSPE, (unsigned)SPU_EXPAND_ELF_SIZE, sCompare);
    return 1;
}

int SpuExpandSubmit(const SpuExpandJob *job) {
    SpuExpandJob *dst;

    if (sState != 1 || job->w == 0u || job->h == 0u || job->dst == 0u || job->src == 0u ||
        job->pal == 0u) {
        return 0;
    }
    /* The SPU's local-store source window and 16 KB DMA commands set these limits. */
    if (job->w * 4u > 16384u || job->pitch < job->w * 4u || job->pitch > 16384u ||
        (job->dst & 15u) != 0u || (job->pitch & 15u) != 0u) {
        return 0;
    }
    if (sJobCount == SPU_EXPAND_MAX_JOBS) {
        void SpuExpandFlush(void);

        SpuExpandFlush();
    }
    if (sState != 1) {
        return 0;
    }
    dst = &sJobs[sJobCount++];
    memcpy(dst, job, sizeof(*dst));
    sDbgJobs++;
    return 1;
}

static void compare_jobs(void) {
    unsigned i;

    if (!sCompare || sCompareBuf == NULL) {
        return;
    }
    for (i = 0; i < sJobCount && sCompare < 2; i++) {
        const SpuExpandJob *job = &sJobs[i];
        uint32_t y, x;

        if ((size_t)job->w * job->h * 4u > 512u * 512u * 4u || job->map == 0u) {
            continue;
        }
        cpu_expand(job, sCompareBuf);
        for (y = 0; y < job->h; y++) {
            const uint32_t *got = (const uint32_t *)(const void *)((const uint8_t *)(uintptr_t)job->dst +
                                                                   (size_t)y * job->pitch);
            const uint32_t *want = (const uint32_t *)(const void *)(sCompareBuf + (size_t)y * job->w * 4u);

            for (x = 0; x < job->w; x++) {
                if (got[x] != want[x]) {
                    fprintf(stderr, "bt3: spu: MISMATCH job=%u %ux%u at %u,%u got %08x want %08x "
                                    "flags=%x src=%08x map=%08x\n",
                            i, job->w, job->h, x, y, got[x], want[x], job->flags, job->src, job->map);
                    fflush(stderr);
                    sCompare = 0;
                    break;
                }
            }
            if (sCompare == 0) {
                break;
            }
        }
        sCompared++;
        if (sCompared == 400) {
            fprintf(stderr, "bt3: spu: compare passed for %u expansions\n", sCompared);
            fflush(stderr);
            sCompare = 0;
        }
    }
}

void SpuExpandFlush(void) {
    uint32_t i;
    int timeout = 0;

    if (sState != 1 || sJobCount == 0) {
        return;
    }
    sBatch++;
    ppu_sync();
    for (i = 0; i < SPU_EXPAND_NSPE; i++) {
        if (sysSpuThreadWriteMb(sThread[i], sJobCount) != 0) {
            timeout = 1;
        }
    }
    if (!timeout) {
        uint64_t start = tb_now();

        for (i = 0; i < SPU_EXPAND_NSPE; i++) {
            while (sDone[i][0] < sBatch) {
                unsigned waited;

                ppu_sync();
                waited = tb_elapsed_us(start, tb_now());
                if (waited > SPU_EXPAND_TIMEOUT_US) {
                    fprintf(stderr, "bt3: spu: thread %u timed out at batch %u (%u jobs)\n",
                            i, (unsigned)sBatch, sJobCount);
                    fflush(stderr);
                    timeout = 1;
                    break;
                }
            }
            if (timeout) {
                break;
            }
        }
        if (!timeout) {
            unsigned waited = tb_elapsed_us(start, tb_now());

            if (waited > sDbgMaxWaitUs) {
                sDbgMaxWaitUs = waited;
            }
            compare_jobs();
        }
    }
    if (timeout) {
        /* The group may still touch the pool: stop it for good and finish this batch on the PPE. */
        sState = -1;
        sysSpuThreadGroupTerminate(sGroup, 0);
        for (i = 0; i < sJobCount; i++) {
            cpu_expand(&sJobs[i], NULL);
        }
        fprintf(stderr, "bt3: spu: expansion disabled; %u jobs done on the PPE\n", sJobCount);
        fflush(stderr);
    }
    sJobCount = 0;
    if ((sBatch & 63u) == 0u) {
        fprintf(stderr, "bt3: spu: batch=%u jobs=%u maxwait=%uus\n", (unsigned)sBatch,
                sDbgJobs, sDbgMaxWaitUs);
        fflush(stderr);
        sDbgJobs = 0;
        sDbgMaxWaitUs = 0;
    }
}

int SpuExpandEnabled(void) {
    return sState == 1;
}
