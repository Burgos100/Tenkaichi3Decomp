/*
 * What things cost on this console, in two lines of its log (test_console_log=1): the emulator's PPU has neither the
 * console's caches nor its order of doing things. Half a second at the start, once the video is on. What needs another
 * thread or an SPU to answer is done on a thread of its own, which the game's leaves behind if it takes a second.
 */
#include <altivec.h>
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <rsx/rsx.h>
#include <sys/mutex.h>
#include <lv2/mutex.h>
#include <sys/sem.h>
#include <sys/spu.h>
#include <sys/systime.h>
#include <sys/thread.h>
#include "ps3diag.h"

#define VIDEO (1024u * 1024u) /* (and spu/bench.c SIZE) */
#define MAIN (2048u * 1024u) /* four times the second cache */
#define LINE 128u

extern const uint8_t bench_elf[]; /* spu/bench.c (halbuild.sh) */

static sys_sem_t sPing, sPong;
static volatile int sTogether;
static volatile uint32_t sSink;

static uint64_t ticks(void) {
    uint64_t t;
    __asm__ __volatile__("sync; mftb %0" : "=r"(t));
    return t;
}

static unsigned mb_s(uint64_t t, uint32_t bytes) { return (unsigned)((uint64_t)bytes * sysGetTimebaseFrequency() / (t + 1) / 1000000u); }
static unsigned tenths(uint64_t t, uint32_t times) { return (unsigned)(t * 10000000000ull / sysGetTimebaseFrequency() / times); } /* of ns */

/* A line of memory every time, from what the caches do not have; `ahead`: asked for so many bytes before. */
static uint64_t read_lines(const uint8_t *from, uint32_t ahead) {
    uint32_t at, sum = 0;
    uint64_t t = ticks();
    for (at = 0; at < MAIN; at += LINE) {
        if (ahead != 0) {
            __builtin_prefetch(from + at + ahead);
        }
        sum += *(const volatile uint32_t *)(from + at);
    }
    sSink = sum;
    return ticks() - t;
}

/* The integer unit and the first cache, as most of the game's code. */
static uint64_t work(int thread) {
    static uint32_t table[2][256];
    uint32_t *w = table[thread], i, x = 1;
    uint64_t t = ticks();
    for (i = 0; i < 400000; i++) {
        x = (x << 5) + x + w[x >> 24];
        w[i & 255] = x ^ i;
    }
    sSink = x;
    return ticks() - t;
}

static void partner(void *arg) {
    int i;
    (void)arg;
    for (i = 0; i < 200; i++) {
        sysSemWait(sPing, 0);
        sysSemPost(sPong, 1);
    }
    sysSemWait(sPing, 0);
    while (sTogether) {
        work(1);
    }
    sysThreadExit(0);
}

static uint8_t *sVideo, *sMemory; /* what the SPU writes to and reads: not given back if it did not finish */
static char sThreads[300], sSpu[200];
static volatile int sThreadsDone, sSpuDone;

static void threads(void) {
    static sys_lwmutex_t light;
    sys_lwmutex_attr_t lightAttr;
    sys_mutex_attr_t heavyAttr;
    sys_mutex_t heavy;
    sys_sem_attr_t semAttr;
    sys_ppu_thread_t tid;
    uint64_t t, lightT, heavyT, wake, alone, both, end;
    int i;

    memset(&lightAttr, 0, sizeof(lightAttr));
    lightAttr.attr_protocol = SYS_LWMUTEX_ATTR_PROTOCOL;
    lightAttr.attr_recursive = SYS_LWMUTEX_ATTR_RECURSIVE;
    sysMutexAttrInitialize(heavyAttr);
    memset(&semAttr, 0, sizeof(semAttr));
    semAttr.attr_protocol = SYS_SEM_ATTR_PROTOCOL;
    semAttr.attr_pshared = SYS_SEM_ATTR_PSHARED;
    if (sysLwMutexCreate(&light, &lightAttr) != 0 || sysMutexCreate(&heavy, &heavyAttr) != 0 || sysSemCreate(&sPing, &semAttr, 0, 1000) != 0 ||
        sysSemCreate(&sPong, &semAttr, 0, 1000) != 0) {
        snprintf(sThreads, sizeof(sThreads), "sin cerrojos");
        return;
    }
    for (i = 0, t = ticks(); i < 1000; i++) {
        sysLwMutexLock(&light, 0);
        sysLwMutexUnlock(&light);
    }
    lightT = ticks() - t;
    for (i = 0, t = ticks(); i < 1000; i++) {
        sysMutexLock(heavy, 0);
        sysMutexUnlock(heavy);
    }
    heavyT = ticks() - t;
    sTogether = 1;
    if (sysThreadCreate(&tid, partner, NULL, 1002, 0x4000, THREAD_JOINABLE, "bt3_medida") != 0) {
        snprintf(sThreads, sizeof(sThreads), "sin segundo hilo");
        return;
    }
    for (i = 0, t = ticks(); i < 200; i++) {
        sysSemPost(sPing, 1);
        sysSemWait(sPong, 0);
    }
    wake = ticks() - t;
    alone = work(0);
    sysSemPost(sPing, 1);
    sysUsleep(300);
    both = work(0);
    sTogether = 0;
    sysThreadJoin(tid, &end);
    sysLwMutexDestroy(&light);
    sysMutexDestroy(heavy);
    sysSemDestroy(sPing);
    sysSemDestroy(sPong);
    snprintf(sThreads, sizeof(sThreads), "cerrojo ligero %u ns, del sistema %u ns; despertar un hilo %u ns; con los dos hilos ocupados cada uno tarda el %u%%",
             tenths(lightT, 1000) / 10, tenths(heavyT, 1000) / 10, tenths(wake, 400) / 10, (unsigned)(both * 100 / (alone + 1)));
}

static void spu(void) {
    static volatile uint32_t result[4] __attribute__((aligned(16)));
    sysSpuImage image;
    sysSpuThreadGroupAttribute groupAttr;
    sysSpuThreadAttribute attr;
    sysSpuThreadArgument args;
    sys_spu_group_t group;
    sys_spu_thread_t thread;
    u32 cause = 0, status = 0;
    uint64_t t;

    sysSpuInitialize(6, 0);
    sysSpuThreadGroupAttributeInitialize(groupAttr);
    sysSpuThreadGroupAttributeName(groupAttr, "bt3_medida");
    sysSpuThreadAttributeInitialize(attr);
    sysSpuThreadArgumentInitialize(args);
    args.arg0 = (u64)(uintptr_t)sVideo;
    args.arg1 = (u64)(uintptr_t)sMemory;
    args.arg2 = (u64)(uintptr_t)result;
    if (sysSpuImageImport(&image, bench_elf, SPU_IMAGE_TYPE_USER) != 0 || sysSpuThreadGroupCreate(&group, 1, 100, &groupAttr) != 0) {
        snprintf(sSpu, sizeof(sSpu), "medidas: el SPU no arranca");
        return;
    }
    if (sysSpuThreadInitialize(&thread, group, 0, &image, &attr, &args) == 0) {
        t = ticks();
        if (sysSpuThreadGroupStart(group) == 0) {
            sysSpuThreadGroupJoin(group, &cause, &status);
        }
        t = ticks() - t;
    }
    sysSpuThreadGroupDestroy(group);
    sysSpuImageClose(&image);
    if (result[2] != 1 || *(volatile uint32_t *)(sVideo + VIDEO - 4) != 0) {
        snprintf(sSpu, sizeof(sSpu), "medidas: el SPU no hace lo suyo");
    } else {
        snprintf(sSpu, sizeof(sSpu), "medidas: un SPU a video %u MB/s, de memoria %u MB/s, arrancarlo y acabar %u us", mb_s(result[0], VIDEO), mb_s(result[1], VIDEO),
                 (unsigned)((t - result[0] - result[1]) * 1000000u / sysGetTimebaseFrequency()));
    }
}

static void threads_job(void *arg) {
    (void)arg;
    threads();
    __atomic_store_n(&sThreadsDone, 1, __ATOMIC_RELEASE);
    sysThreadExit(0);
}

static void spu_job(void *arg) {
    (void)arg;
    spu();
    __atomic_store_n(&sSpuDone, 1, __ATOMIC_RELEASE);
    sysThreadExit(0);
}

/* 0: it has not finished in a second. */
static int within_a_second(void (*job)(void *), volatile int *done) {
    sys_ppu_thread_t tid;
    s64 end = sysGetSystemTime() + 1000000;

    if (sysThreadCreate(&tid, job, NULL, 1001, 0x4000, 0, "bt3_medidas") != 0) {
        return 0;
    }
    while (!__atomic_load_n(done, __ATOMIC_ACQUIRE) && sysGetSystemTime() < end) {
        sysUsleep(1000);
    }
    return __atomic_load_n(done, __ATOMIC_ACQUIRE);
}

void Port_Bench(void) {
    uint8_t *video = rsxMemalign(LINE, VIDEO), *a = memalign(LINE, MAIN + 1024), *b = memalign(LINE, MAIN + 1024);
    uint64_t t, w4, w8, w16, copy, crooked, up, miss, ahead, held, kept, shift;
    char text[1300];
    uint32_t i, x = 5;
    int n, answered;

    if (video == NULL || a == NULL || b == NULL) {
        Port_DiagStage("medidas: sin memoria");
    } else {
        memset(a, 1, MAIN + 1024);
        memset(b, 2, MAIN + 1024);
        for (i = 0, t = ticks(); i < VIDEO / 4; i += 4) {
            volatile uint32_t *o = (volatile uint32_t *)video + i;
            o[0] = i, o[1] = i, o[2] = i, o[3] = i;
        }
        w4 = ticks() - t;
        for (i = 0, t = ticks(); i < VIDEO / 8; i += 4) {
            volatile uint64_t *o = (volatile uint64_t *)video + i;
            o[0] = i, o[1] = i, o[2] = i, o[3] = i;
        }
        w8 = ticks() - t;
        for (i = 0, t = ticks(); i < VIDEO; i += 64) {
            __vector unsigned char v = vec_splat_u8(3);
            vec_st(v, 0, video + i), vec_st(v, 16, video + i), vec_st(v, 32, video + i), vec_st(v, 48, video + i);
            __asm__ __volatile__("" ::: "memory");
        }
        w16 = ticks() - t;
        miss = read_lines(a, 0);
        ahead = read_lines(b, 1024);
        t = ticks();
        memcpy(b, a, MAIN);
        copy = ticks() - t;
        t = ticks();
        memcpy(a, b + 4, MAIN);
        crooked = ticks() - t;
        t = ticks();
        memcpy(video, a, VIDEO);
        up = ticks() - t;
        for (i = 0, t = ticks(); i < 20000; i++) { /* the next load reads what was just stored */
            __asm__ __volatile__("stw %0,0(%1); lwz %0,0(%1); addi %0,%0,1" : "+r"(x) : "b"(a) : "memory");
        }
        held = ticks() - t;
        for (i = 0, t = ticks(); i < 20000; i++) { /* or something else */
            __asm__ __volatile__("stw %0,0(%1); lwz %0,512(%1); addi %0,%0,1" : "+r"(x) : "b"(a) : "memory");
        }
        kept = ticks() - t;
        for (i = 0, t = ticks(); i < 20000; i++) {
            __asm__ __volatile__("slw %0,%0,%1; ori %0,%0,1" : "+r"(x) : "r"(i & 1));
        }
        shift = ticks() - t;
        n = snprintf(text, sizeof(text), "medidas: a video de 4 en 4 bytes %u MB/s, de 8 %u, de 16 %u; copiar %u MB/s, sin alinear %u, a video %u; "
                     "linea de memoria %u ns, pedida antes %u; leer lo recien escrito %u,%u ns, otra cosa %u,%u; desplazar por registro %u,%u ns; ",
                     mb_s(w4, VIDEO), mb_s(w8, VIDEO), mb_s(w16, VIDEO), mb_s(copy, MAIN), mb_s(crooked, MAIN), mb_s(up, VIDEO),
                     tenths(miss, MAIN / LINE) / 10, tenths(ahead, MAIN / LINE) / 10, tenths(held, 20000) / 10, tenths(held, 20000) % 10,
                     tenths(kept, 20000) / 10, tenths(kept, 20000) % 10, tenths(shift, 20000) / 10, tenths(shift, 20000) % 10);
        answered = within_a_second(threads_job, &sThreadsDone);
        sTogether = 0; /* (the partner does not go on beside the game) */
        snprintf(text + n, sizeof(text) - (size_t)n, "%s", answered ? sThreads : "los hilos no contestan");
        Port_DiagStage(text);
        sVideo = video;
        sMemory = a;
        if (!within_a_second(spu_job, &sSpuDone)) {
            Port_DiagStage("medidas: el SPU no contesta");
            free(b);
            return;
        }
        Port_DiagStage(sSpu);
    }
    rsxFree(video);
    free(a);
    free(b);
}
