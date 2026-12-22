/*
 * PS3: the sound's output and its files.
 *
 * Mixer thread: keeps the audio port's ring of blocks LEAD blocks ahead of the one being played (Port_MixBlock,
 * ps3mix.c). The port plays from that ring by itself, so the few microseconds the game may hold the lock never reach
 * the output. It allocates nothing and reads no file.
 * Loader thread: reads the ADX files (up to 4.5 MB) in pieces while they already play.
 *
 * Neither thread may call the C library beyond memcpy/memset: newlib runs here with one state for the whole program
 * (ps3memory.c, __getreent). Files go through the system calls; what there is to say is said by the game's thread.
 *
 * Setting test_sound_dump=1 also writes what is played to sound.pcm (Port_WritePath) (48 kHz, stereo, 16-bit big-endian).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <audio/audio.h>
#include <sys/file.h>
#include <sys/mutex.h>
#include <sys/systime.h>
#include <sys/thread.h>
#include <sysmodule/sysmodule.h>
#include "ps3_config.h"
#include "ps3audio.h"
#include "ps3diag.h"

#define LEAD 3            /* blocks of 5.3 ms */
#define LOADS 32          /* 16 players, and as many dropped while they were being read */
#define PIECE 0x10000
#define DUMP_BLOCKS 64

extern int Port_AfsLookup(const char *rel, char *path, size_t n, long *base, long *size); /* plat_file.c */
extern int Port_Setting(const char *name, int def); /* plat_settings.c */

static audioPortConfig sConfig;
static sys_mutex_t sMutex;
static unsigned sBlocks, sLate, sWorstUs; /* written by the mixer thread, for the log */
static int sStop, sStopped; /* leaving the game: asked, and the mixer has let go of the port */
static u32 sPort;

void Port_AudioStats(unsigned *late, unsigned *worstUs) {
    *late = sLate;
    *worstUs = sWorstUs;
}

void Port_AudioLock(void) { sysMutexLock(sMutex, 0); }
void Port_AudioUnlock(void) { sysMutexUnlock(sMutex); }

/* ------------------------------------------------------------------------------------------ the dump */

static int sDump;
static int16_t sDumpRing[DUMP_BLOCKS][PORT_MIX_FRAMES * 2];
static volatile uint32_t sDumpIn, sDumpOut; /* the mixer's and the loader's position */

static void dump_put(const float *block) {
    int16_t *d = sDumpRing[sDumpIn % DUMP_BLOCKS];
    int i;
    if (sDumpIn - __atomic_load_n(&sDumpOut, __ATOMIC_ACQUIRE) >= DUMP_BLOCKS) {
        return;
    }
    for (i = 0; i < PORT_MIX_FRAMES * 2; i++) {
        d[i] = (int16_t)(block[i] * 32767.0f);
    }
    __atomic_store_n(&sDumpIn, sDumpIn + 1, __ATOMIC_RELEASE);
}

static void dump_write(s32 fd) {
    while (sDumpOut != __atomic_load_n(&sDumpIn, __ATOMIC_ACQUIRE)) {
        u64 done;
        sysLv2FsWrite(fd, sDumpRing[sDumpOut % DUMP_BLOCKS], sizeof(sDumpRing[0]), &done);
        __atomic_store_n(&sDumpOut, sDumpOut + 1, __ATOMIC_RELEASE);
    }
}

/* ------------------------------------------------------------------------------------------ the mixer thread */

static void mixer_thread(void *arg) {
    const volatile u64 *reading = (const volatile u64 *)(u64)sConfig.readIndex;
    float *ring = (float *)(u64)sConfig.audioDataStart;
    const u32 n = (u32)sConfig.numBlocks;
    u32 next = 1;
    (void)arg;
    while (!__atomic_load_n(&sStop, __ATOMIC_ACQUIRE)) {
        u32 now = (u32)*reading, ahead = (next + n - now) % n; /* next is that many blocks after the one played */
        if (ahead == 0 || ahead > LEAD + 1) { /* the port overtook this thread */
            next = (now + 1) % n;
            ahead = 1;
            sLate++;
        }
        for (; ahead <= LEAD; ahead++) {
            u64 t = sysGetSystemTime();
            float *block = ring + next * PORT_MIX_FRAMES * 2;
            Port_MixBlock(block);
            if (sDump) {
                dump_put(block);
            }
            t = sysGetSystemTime() - t;
            if (t > sWorstUs) {
                sWorstUs = (unsigned)t;
            }
            sBlocks++;
            next = (next + 1) % n;
        }
        sysUsleep(2000);
    }
    __atomic_store_n(&sStopped, 1, __ATOMIC_RELEASE);
    sysThreadExit(0);
}

/* The port is the system's: it is given back before the process ends. (Without the mixer's answer it is left alone:
   the exit may have come from inside the sound's lock.) */
static void audio_stop(void) {
    int i;
    __atomic_store_n(&sStop, 1, __ATOMIC_RELEASE);
    for (i = 0; i < 100 && !__atomic_load_n(&sStopped, __ATOMIC_ACQUIRE); i++) {
        sysUsleep(1000);
    }
    if (sStopped) {
        audioPortStop(sPort);
        audioPortClose(sPort);
        audioQuit();
    }
}

/* ------------------------------------------------------------------------------------------ the files */

enum { FREE, READING, READY, DROPPED, CLOSED }; /* the loader takes READING to READY and DROPPED to CLOSED */
static PortLoad sLoads[LOADS];

static void read_piece(PortLoad *l) {
    uint32_t left = l->size - l->got;
    u64 n = 0;
    int from = READING;
    if (l->state == READING && left > 0) {
        u64 t = sysGetSystemTime();
        if (sysLv2FsRead(l->fd, l->buf + l->got, left < PIECE ? left : PIECE, &n) != 0 || n == 0) {
            memset(l->buf + l->got, 0, left); /* (plays as silence; Port_LoadDrop says so) */
            l->failed = 1;
            n = left;
        }
        Port_DiagRead(n, sysGetSystemTime() - t);
        __atomic_store_n(&l->got, l->got + (uint32_t)n, __ATOMIC_RELEASE);
        if (l->got < l->size) {
            return;
        }
    }
    sysLv2FsClose(l->fd);
    if (!__atomic_compare_exchange_n(&l->state, &from, READY, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&l->state, CLOSED, __ATOMIC_RELEASE);
    }
}

static void loader_thread(void *arg) {
    s32 dump = -1;
    int i, busy;
    (void)arg;
    if (sDump && sysLv2FsOpen(Port_WritePath("sound.pcm"), SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC, &dump, 0666, NULL, 0) != 0) {
        dump = -1;
    }
    for (;;) {
        for (i = busy = 0; i < LOADS; i++) {
            int state = __atomic_load_n(&sLoads[i].state, __ATOMIC_ACQUIRE);
            if (state == READING || state == DROPPED) {
                read_piece(&sLoads[i]);
                busy = 1;
            }
        }
        if (dump >= 0) {
            dump_write(dump);
        }
        if (!busy) {
            sysUsleep(4000);
        }
    }
}

static void load_free(PortLoad *l) {
    if (l->failed) {
        fprintf(stderr, "bt3: a sound file could not be read to its end\n");
    }
    free(l->buf);
    l->buf = NULL;
    l->state = FREE;
}

PortLoad *Port_LoadStart(const char *path) {
    char host[600];
    long base = 0, size = 0;
    PortLoad *l = NULL;
    s32 fd;
    u64 n;
    int i;

    for (i = 0; i < LOADS; i++) {
        if (__atomic_load_n(&sLoads[i].state, __ATOMIC_ACQUIRE) == CLOSED) {
            load_free(&sLoads[i]);
        }
        if (l == NULL && sLoads[i].state == FREE) {
            l = &sLoads[i];
        }
    }
    if (sDump) {
        fprintf(stderr, "snd: %.1f s: %u blocks (%u kept), %u late, slowest %u us; load %s\n", (double)sysGetSystemTime() / 1e6, sBlocks,
                sDumpIn, sLate, sWorstUs, path);
    }
    if (!Port_AfsLookup(path, host, sizeof(host), &base, &size)) { /* a loose file of the disc, by its own path */
        snprintf(host, sizeof(host), "%s", path);
    }
    if (l == NULL || sysLv2FsOpen(host, SYS_O_RDONLY, &fd, 0, NULL, 0) != 0) {
        return NULL;
    }
    if (size == 0 && sysLv2FsLSeek64(fd, 0, SEEK_END, &n) == 0) {
        size = (long)n;
    }
    l->size = (uint32_t)size;
    l->failed = 0;
    l->buf = size > 0 ? malloc((size_t)size) : NULL;
    if (l->buf == NULL || sysLv2FsLSeek64(fd, (u64)base, SEEK_SET, &n) != 0 ||
        sysLv2FsRead(fd, l->buf, size < 2048 ? (u64)size : 2048, &n) != 0 || n == 0) {
        fprintf(stderr, "bt3: cannot load %s (%ld bytes)\n", path, size);
        sysLv2FsClose(fd);
        free(l->buf);
        l->buf = NULL;
        return NULL;
    }
    l->fd = fd;
    l->got = (uint32_t)n;
    __atomic_store_n(&l->state, READING, __ATOMIC_RELEASE);
    return l;
}

void Port_LoadDrop(PortLoad *l) {
    int from = READING;
    if (l != NULL && !__atomic_compare_exchange_n(&l->state, &from, DROPPED, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        load_free(l); /* (READY: the loader is done with it) */
    }
}

/* ------------------------------------------------------------------------------------------ the start */

static int start_thread(void (*entry)(void *), int priority, char *name) {
    sys_ppu_thread_t tid;
    s32 rc = sysThreadCreate(&tid, entry, NULL, priority, 0x10000, THREAD_JOINABLE, name);
    if (rc != 0) {
        fprintf(stderr, "bt3: sound: thread %s: %08x\n", name, (unsigned)rc);
        return 0;
    }
    sysThreadDetach(tid);
    return 1;
}

int Port_AudioStart(void) {
    audioPortParam param;
    sys_mutex_attr_t attr;
    s32 rc;

    sDump = Port_Setting("test_sound_dump", 0) != 0;
    sysMutexAttrInitialize(attr);
    attr.attr_protocol = SYS_MUTEX_PROTOCOL_PRIO_INHERIT;
    attr.attr_recursive = SYS_MUTEX_ATTR_RECURSIVE;
    param.numChannels = AUDIO_PORT_2CH;
    param.numBlocks = AUDIO_BLOCK_8;
    param.attrib = AUDIO_PORT_INITLEVEL;
    param.level = 1.0f;
    sysModuleLoad(SYSMODULE_AUDIO); /* (loaded already is not an error; anything else shows in audioInit) */
    if ((rc = sysMutexCreate(&sMutex, &attr)) != 0 || (rc = audioInit()) != 0 || (rc = audioPortOpen(&param, &sPort)) != 0 ||
        (rc = audioGetPortConfig(sPort, &sConfig)) != 0 || (rc = audioPortStart(sPort)) != 0) {
        fprintf(stderr, "bt3: sound: no audio port: %08x\n", (unsigned)rc);
        return 0;
    }
    /* above the game's thread (1001); the mixer above the loader */
    if (!start_thread(mixer_thread, 100, "bt3_mixer")) {
        return 0;
    }
    atexit(audio_stop);
    return start_thread(loader_thread, 500, "bt3_loader");
}
