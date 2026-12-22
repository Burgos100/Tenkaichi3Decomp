/*
 * The same sound orders given to the PC's sound code and to the PS3's, on a PC (see run.sh). Writes what is heard,
 * 48 kHz stereo floats in this machine's order. Three builds:
 *   sdl   snd_se.c and snd_adx.c as the PC has them, with the real SDL3 mixing      -DTEST_SDL
 *   mix   the same two with the PS3's mixer (ps3mix.c), still on x86
 *   ps3   the PS3 build's own objects, big-endian                                   -DPORT_PS3
 *   test_snd <DATA folder> <scenario: se, adx, all> <out> [seconds]
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include "ps3audio.h"

#define FRAMES PORT_MIX_FRAMES

extern int sceSifCallRpc(void *client, int fno, int mode, void *send, int sendSize, void *recv, int recvSize, void *cb, void *arg);
extern int func_002967C0(int block, int cmd, int core, int mode, void *iopAddr, uint32_t spuAddr, uint32_t size);
extern void *ADXT_Create(int maxnch, void *work, int worksize);
extern void ADXT_StartAfs(void *adxt, int patid, int fid), ADXT_Stop(void *adxt), ADXT_Pause(void *adxt, int sw);
extern void ADXT_SetOutVol(void *adxt, int vol), ADXT_SetOutPan(void *adxt, int chan, int pan), ADXT_SetOutputMono(int flag);
extern int ADXT_GetStat(void *adxt);

/* what the two files ask of the rest of the program */
unsigned gGsFrame = 100;
int gPortResim, gPortAdxCount;
char gPortAdxView[16 * 512];
int GsGpu_Enabled(void) { return 1; }
const char *Port_GetEnv(const char *name) { (void)name; return NULL; }
int Port_SpeedMilli(void) { return 1000; }
int Port_Setting(const char *name, int def) { (void)name; return def; }
int Port_NetResim(void) { return 0; }
int PortSongs_IsFile(const char *path) { (void)path; return 0; }
int Port_FileExists(const char *path) { (void)path; return 1; }
void *Port_Ps3MapAddr(uint32_t addr) { return (void *)(uintptr_t)addr; }
uint32_t Port_Ps3EncodeAddr(const volatile void *p) { return (uint32_t)(uintptr_t)p; }
int Port_FilePath(int ptid, int flid, const char *fname, char *out, int size) {
    (void)fname;
    return snprintf(out, (size_t)size, "pzs3us%d/%05d.bin", ptid, flid) > 0;
}
void *__getreent(void) { static uint64_t zero[256]; return zero; } /* (the console's C library) */

static const char *sData;
uint8_t *Port_FileLoad(const char *path, long *size) {
    char afs[512];
    uint8_t e[8], *b;
    uint32_t off, n;
    int id = atoi(path + 8);
    FILE *f;
    snprintf(afs, sizeof(afs), "%s/PZS3US%c.AFS", sData, path[6]);
    f = fopen(afs, "rb");
    if (f == NULL || fseek(f, 8 + id * 8L, SEEK_SET) || fread(e, 1, 8, f) != 8) { perror(afs); exit(2); }
    off = e[0] | e[1] << 8 | e[2] << 16 | (uint32_t)e[3] << 24;
    n = e[4] | e[5] << 8 | e[6] << 16 | (uint32_t)e[7] << 24;
    b = calloc(1, n + 2048);
    if (b == NULL || fseek(f, off, SEEK_SET) || fread(b, 1, n, f) != n) { perror(path); exit(2); }
    fclose(f);
    *size = n;
    return b;
}

#ifdef TEST_SDL
#include <SDL3/SDL.h>
#include <dlfcn.h>
/* a device nobody opens: the streams bound to it are asked for their sound here, block by block */
static SDL_AudioStream *sBound[32];
extern unsigned Port_NetTick(void);
unsigned Port_NetTick(void) { return 0; }
int Port_NetSession(void) { return 0; }
int Port_NetActive(void) { return 0; }
int Port_NetVoiceAlt(void) { return 0; }
float PortA11y_StreamGain(const void *p) { (void)p; return 1.0f; }
void PortA11y_StreamStart(const char *p) { (void)p; }
int PortMa_Format(const char *p) { (void)p; return 0; }
int PortMa_Blanks(const char *p) { (void)p; return 0; }
void *PortMa_Start(const char *p, int l) { (void)p; (void)l; return NULL; }
void PortMa_Stop(void *h) { (void)h; }
void PortMa_SetPan(void *h, int a, int b) { (void)h; (void)a; (void)b; }
void PortMa_Pause(void *h, int p) { (void)h; (void)p; }
int PortMa_AtEnd(void *h) { (void)h; return 1; }
void PortMa_SetMono(int m) { (void)m; }
void PortMa_SetVolume(void *h, float g) { (void)h; (void)g; }
SDL_AudioDeviceID SDL_OpenAudioDevice(SDL_AudioDeviceID id, const SDL_AudioSpec *spec) { (void)id; (void)spec; return 1; }
bool SDL_InitSubSystem(SDL_InitFlags f) { (void)f; return true; }
bool SDL_ResumeAudioDevice(SDL_AudioDeviceID d) { (void)d; return true; }
const char *SDL_GetCurrentAudioDriver(void) { return "test"; }
bool SDL_BindAudioStream(SDL_AudioDeviceID d, SDL_AudioStream *s) {
    SDL_AudioSpec out = {SDL_AUDIO_F32, 2, 48000};
    int k = 0;
    (void)d;
    while (sBound[k] != NULL) k++;
    sBound[k] = s;
    return SDL_SetAudioStreamFormat(s, NULL, &out);
}
void SDL_DestroyAudioStream(SDL_AudioStream *s) {
    int k;
    for (k = 0; k < 32; k++) if (sBound[k] == s) sBound[k] = NULL;
    ((void (*)(SDL_AudioStream *))dlsym(RTLD_NEXT, "SDL_DestroyAudioStream"))(s);
}
void Port_MixBlock(float *out) {
    float one[FRAMES * 2];
    int k, i, n;
    memset(out, 0, sizeof(one));
    for (k = 0; k < 32; k++) {
        if (sBound[k] == NULL) continue;
        n = SDL_GetAudioStreamData(sBound[k], one, sizeof(one)) / 4;
        for (i = 0; i < n; i++) out[i] += one[i];
    }
    for (i = 0; i < FRAMES * 2; i++) out[i] = out[i] > 1.0f ? 1.0f : out[i] < -1.0f ? -1.0f : out[i];
}
#else
int Port_AudioStart(void) { return 1; }
void Port_AudioLock(void) {}
void Port_AudioUnlock(void) {}
#endif

#ifdef PORT_PS3
extern void Port_FileToNative(int id, void *file, int size);
/* the loader thread's part: a piece more of every file each block */
static PortLoad sLoads[256];
static int sLoadCount;
PortLoad *Port_LoadStart(const char *path) {
    PortLoad *l = &sLoads[sLoadCount++];
    long n;
    l->buf = Port_FileLoad(path, &n);
    l->size = (uint32_t)n;
    l->got = n < 2048 ? (uint32_t)n : 2048;
    return l;
}
void Port_LoadDrop(PortLoad *l) { if (l != NULL) { free(l->buf); l->size = l->got = 0; } }
static void more(void) {
    int i;
    for (i = 0; i < sLoadCount; i++) sLoads[i].got = sLoads[i].size - sLoads[i].got > 65536 ? sLoads[i].got + 65536 : sLoads[i].size;
}
#else
static void more(void) {}
#endif

/* ------------------------------------------------------------------------------------------ the game's part */

typedef struct Cmd { uint8_t type, loop; uint16_t handle; uint8_t bank, id, volume, pan; int32_t pitch; } Cmd;
static struct { uint32_t count; Cmd cmd[32]; } sQueue;
static int32_t sW[4];
static uint8_t sTables[8][0x4000]; /* (static: below 4 GB, as the game's memory) */
static uint8_t sStage[0xA4800];
static const uint32_t kSpu[8] = {0x5010, 0, 0x10000, 0xA0000, 0xB4000, 0x143000};
static int sVags[8];

static void rpc(int fno) { int32_t r[16]; sceSifCallRpc(NULL, fno, 0, sW, 16, r, 64, NULL, NULL); }

static void bank(int slot, int id) {
    char path[32];
    long n;
    uint8_t *f;
    uint32_t *w;
    struct { uint32_t data, addr; int32_t size, mode; } d;
    extern uint32_t sceSifSetDma(void *d, int count);
    snprintf(path, sizeof(path), "pzs3us1/%05d.bin", id - 1);
    f = Port_FileLoad(path, &n);
#ifdef PORT_PS3
    Port_FileToNative(id, f, (int)n);
#endif
    w = (uint32_t *)f;
    memcpy(sStage, f + w[2], w[4] - w[2]); /* (the two tables, through static memory) */
    d.data = (uint32_t)(uintptr_t)sStage;
    d.addr = (uint32_t)(uintptr_t)sTables[slot];
    d.size = (int32_t)(w[4] - w[2]);
    d.mode = 0;
    sceSifSetDma(&d, 1);
    sVags[slot] = (int)*(uint32_t *)(sTables[slot] + *(uint32_t *)(sTables[slot] + 0x30) + 12) + 1;
    memcpy(sStage, f + w[1], w[2] - w[1]);
    func_002967C0(1, 0x80D0, 1, 0, sStage, kSpu[slot], w[2] - w[1]);
    sW[0] = 1 << slot;
    sW[1] = (int32_t)kSpu[slot];
    sW[2] = (int32_t)(uintptr_t)sTables[slot];
    sW[3] = sW[2] + (int32_t)(w[3] - w[2]);
    rpc(3);
    free(f);
}

static uint32_t sSeed = 1;
static int rnd(int n) { sSeed = sSeed * 1103515245u + 12345u; return (int)((sSeed >> 12) % (uint32_t)n); }

static void effects(int t) {
    static const int slots[5] = {0, 2, 3, 4, 5};
    static uint16_t serial;
    int i, n = rnd(8) == 0 ? 1 + rnd(3) : 0;
    memset(&sQueue, 0, sizeof(sQueue));
    for (i = 0; i < n; i++) {
        Cmd *c = &sQueue.cmd[sQueue.count++];
        int slot = slots[rnd(5)];
        c->type = (uint8_t)(rnd(6) == 0 ? 1 + rnd(2) : 0);
        c->bank = (uint8_t)(1 << slot);
        c->id = (uint8_t)rnd(sVags[slot]);
        c->volume = (uint8_t)rnd(128);
        c->pan = (uint8_t)rnd(128);
        c->pitch = rnd(3) == 0 ? rnd(2401) - 1200 : 0;
        c->handle = c->type == 2 ? (uint16_t)(serial - 1 - rnd(4)) : serial++;
    }
    if (sQueue.count != 0) sceSifCallRpc(NULL, 0xD, 0, &sQueue, sizeof(sQueue), NULL, 0, NULL, NULL);
    if (t % 400 == 200) { sW[0] = 0x3C; sW[1] = 1; rpc(6); }                 /* pause, and on */
    if (t % 400 == 230) { sW[0] = 0x3C; sW[1] = 0; rpc(6); }
    if (t == 500) { sW[0] = 0x10; rpc(0xA); }                                /* another fighter: stop, then load */
    if (t == 502) bank(4, 0xD1B);
    if (t == 700) { sW[0] = 1; rpc(5); }                                     /* mono, and stereo */
    if (t == 800) { sW[0] = 0; rpc(5); }
}

static void *sPlayer[6];
static int sEnds;

static void begin(int k, int fid, int vol, int pan) {
    ADXT_SetOutPan(sPlayer[k], 0, pan);
    ADXT_SetOutPan(sPlayer[k], 1, pan);
    ADXT_SetOutVol(sPlayer[k], vol);
    ADXT_StartAfs(sPlayer[k], 2, fid);
}

static void streams(int t, int pauses) {
    int k;
    if (t == 0) {
        for (k = 0; k < 6; k++) sPlayer[k] = ADXT_Create(2, NULL, 0);
        ADXT_SetOutPan(sPlayer[0], 0, -15);
        ADXT_SetOutPan(sPlayer[0], 1, 15);
        ADXT_SetOutVol(sPlayer[0], -60);
        ADXT_StartAfs(sPlayer[0], 2, 64985); /* a song, stereo */
        begin(1, 1623, -100, 0);             /* loops every 0.6 s */
    }
    for (k = 2; k < 6; k++) { /* voices and streamed effects, one after the other; by the clock when it is SDL's
                                 mixing to compare with (a stream's end is told as its last piece is taken, and SDL
                                 takes pieces at other moments) */
        if (pauses ? ADXT_GetStat(sPlayer[k]) != 3 : t % 120 == k * 20) {
            sEnds++;
            begin(k, 38000 + sEnds * 7 + k * 100, -30 * k, k * 5 - 17);
        }
    }
    if (t == 300) ADXT_SetOutVol(sPlayer[0], -200);
    if (t == 400) ADXT_SetOutVol(sPlayer[0], -30);
    if (t == 600) ADXT_Stop(sPlayer[1]);
    if (t == 640) begin(1, 1623, -100, 7);
    if (pauses && t % 250 == 100) for (k = 2; k < 6; k++) ADXT_Pause(sPlayer[k], 1);
    if (pauses && t % 250 == 130) for (k = 2; k < 6; k++) ADXT_Pause(sPlayer[k], 0);
    if (t == 750) ADXT_SetOutputMono(1);
    if (t == 820) ADXT_SetOutputMono(0);
}

int main(int argc, char **argv) {
    static float out[FRAMES * 2];
    int t, k, ticks = (argc > 4 ? atoi(argv[4]) : 20) * 125 / 2;
    int se, adx;
    struct timeval a, b;
    double worst = 0, sum = 0;
    FILE *f;
    if (argc < 4) return 2;
    sData = argv[1];
    se = strcmp(argv[2], "adx") != 0;
    adx = strcmp(argv[2], "se") != 0;
    f = fopen(argv[3], "wb");
    if (se) {
        rpc(0);
        sW[0] = 0xFF; sW[1] = 0x7F; rpc(7);
        bank(0, 0x14B); bank(2, 0x14A); bank(3, 0x14D); bank(4, 0xBDA); bank(5, 0xC80);
    }
    for (t = 0; t < ticks; t++) { /* a tick: three blocks, 16 ms */
        if (se) effects(t);
        if (adx) streams(t, se);
        for (k = 0; k < 3; k++) {
            double us;
            more();
            gettimeofday(&a, NULL);
            Port_MixBlock(out);
            gettimeofday(&b, NULL);
            us = (double)(b.tv_sec - a.tv_sec) * 1e6 + (double)(b.tv_usec - a.tv_usec);
            sum += us;
            if (us > worst) worst = us;
            fwrite(out, sizeof(out), 1, f);
        }
    }
    fclose(f);
    printf("%s: %d ticks, %d streams started, block %.0f us on average, %.0f at worst\n", argv[2], ticks, sEnds, sum / ticks / 3, worst);
    return 0;
}
