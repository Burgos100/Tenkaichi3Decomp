/*
 * The console's side of the program for Linux on big-endian ppc64 (run.sh runs it under qemu): no picture (the RSX's
 * commands are written, with test_draw_every=1 for every step, and go nowhere), no sound, no pads, and a clock that only moves when it is asked for or slept on. Everything else of the program is the PS3
 * build's own objects, so a fight here is the console's, with the rounding the emulator RPCS3 does not have.
 *   program <its folder: bt3_settings.txt, EBOOT.BIN.dat> <the disc's folder>
 * The end of its log says which exceptional float results came up, in how many vertical blanks each.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include "../../ps3/ps3audio.h"
#include "../../ps3/ps3draw.h"

/* ---- what the program takes from newlib: the layouts are ps3dev's (<sys/reent.h>, <sys/stat.h>, <ctype.h>) */
static struct { int err; void *in, *out, *errfile; char rest[4096]; } sReent;
void *_impure_ptr = &sReent;
static char sCtype[257];
const char *__ctype_ptr__ = sCtype;

int __wrap_stat(const char *path, uint8_t *out) {
    struct stat64 st;
    if (stat64(path, &st) != 0) { /* (stat would be this function) */
        return -1;
    }
    memset(out, 0, 104);
    *(uint32_t *)(out + 4) = st.st_mode;
    *(uint64_t *)(out + 16) = st.st_size;
    *(uint64_t *)(out + 40) = st.st_mtime;
    return 0;
}
void *__wrap_opendir(const char *path) { return NULL; }
int __wrap_open(const char *path, int flags, int mode) { return flags == 0 ? open64(path, O_RDONLY) : -1; } /* (the start's log; newlib's flags are others) */
int __wrap_pthread_mutex_lock(void *m) { return 0; }
int __wrap_pthread_mutex_unlock(void *m) { return 0; }

/* ---- the console */
extern int Port_Setting(const char *name, int def); /* plat_settings.c */
static const char *sFolder, *sDisc;
static uint64_t sNow = 1000000000; /* ns */
static const char *in_folder(const char *folder, const char *name) {
    static char ring[8][512];
    static unsigned next;
    char *path = ring[next++ % 8];
    snprintf(path, 512, "%s/%s", folder, name);
    return path;
}
const char *Port_GamePath(const char *name) { return strcmp(name, "bt3-usa") == 0 ? sDisc : in_folder(sFolder, name); }
const char *Port_WritePath(const char *name) { return in_folder(sFolder, name); }
int __wrap_clock_gettime(int id, struct timespec *t) { sNow += 1000; t->tv_sec = sNow / 1000000000; t->tv_nsec = sNow % 1000000000; return 0; }
int __wrap_nanosleep(const struct timespec *t, struct timespec *left) { sNow += t->tv_sec * 1000000000ull + t->tv_nsec; return 0; }
uint64_t sysGetSystemTime(void) { return (sNow += 1000) / 1000; }
uint64_t sysGetTimebaseFrequency(void) { return 79800000; }

const char *volatile gPortLastFile;
unsigned gPortOversleepUs;
void Port_DiagBlank(void) {}
void Port_DiagSize(unsigned from, unsigned to, unsigned us, const uint32_t *times) {}
void Port_DiagPhoto(int number) {}
void Port_DiagPanel(const char *setting, int on) {}
int Port_Ps3VideoPhoto(uint32_t offset, uint32_t pitch, uint32_t w, uint32_t h) { return 0; }
void Port_DiagFrame(unsigned long long a, unsigned long long b, unsigned long long c, unsigned long long d) {}
uint64_t gListPart[16], gListPartAt; /* (ps3parts.h) */
uint32_t gListCount[16];
uint32_t gRsxSecDraws[16];
int gListPartNow;
void Port_DiagList(int skipped) {}
int Port_DiagStage(const char *what) { fprintf(stderr, "stage: %s\n", what); return 1; }
void Port_DiagRead(uint64_t bytes, uint64_t since, int game) {}

int Port_PadConnected(int port) { return 1; } /* (a fight without its pads is paused) */
int Port_PadRead(int port, unsigned char *data) { return 0; }
void Port_PadVibrate(int port, int a, int b) {}
void Port_Ps3VideoPoll(void) {}
int Port_Ps3VideoFps60(int on) { return on; }
void Port_Ps3VideoSection(int section) {}
int Port_Ps3VideoTile(int index, uint32_t offset, uint32_t size, uint32_t pitch, int bank) { return 0; }
int Port_Ps3VideoTileScreens(int on) { return 0; }
void Port_Ps3VideoTimes(uint64_t *waitNs, uint64_t *rsxNs, uint32_t *pictures) { *waitNs = *rsxNs = *pictures = 0; }
void Port_Ps3VideoPresent(const uint32_t *p, uint32_t w, uint32_t h) {}
void Port_TimelineMark(const char *what) {}

/* the RSX: memory and a command buffer (PSL1GHT's gcmContextData, addresses of 32 bits), begun anew for each picture */
static struct { uint64_t *at; uint32_t size; } sRsxMemory[32];
void *rsxMemalign(uint32_t align, uint32_t size) { /* at the same addresses in every run: they are in the commands */
    static int n;
    static uint8_t *at;
    if (at == NULL) {
        at = mmap((void *)0x40000000, 512 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
    }
    at += -(uintptr_t)at & (align - 1);
    sRsxMemory[n].size = size;
    sRsxMemory[n].at = (uint64_t *)at;
    at += size;
    return sRsxMemory[n++].at;
}
static struct { uint32_t begin, end, current, callback; } sGcm;
void *Port_Ps3VideoContext(void) {
    if (sGcm.begin == 0) {
        sGcm.current = sGcm.begin = (uint32_t)(uintptr_t)rsxMemalign(128, 4 << 20);
        sGcm.end = sGcm.begin + (4 << 20);
    }
    return &sGcm;
}
int gcmAddressToOffset(const void *p, uint32_t *offset) { *offset = (uint32_t)(uintptr_t)p; return 0; }
int rsxAddressToOffset(const void *p, uint32_t *offset) { return gcmAddressToOffset(p, offset); }
int Port_Ps3VideoBeginRsx(uint32_t *offset, uint32_t *pitch, uint32_t *width, uint32_t *height, uint32_t **pixels) {
    *offset = 0, *pitch = 1280 * 4, *width = 1280, *height = 720;
    return 0;
}
void Port_Ps3VideoPictureRect(uint32_t *x, uint32_t *y, uint32_t *w, uint32_t *h) { *x = *y = 0, *w = 1280, *h = 720; }
int Port_Ps3VideoTestWantsFrame(void) { return 0; }
void Port_Ps3VideoTestDumpRsx(uint32_t offset, uint32_t pitch, uint32_t width, uint32_t height) {}
static uint64_t hash(uint64_t h, const uint64_t *p, uint32_t size) {
    for (; size >= 8; size -= 8) {
        h = (h ^ *p++) * 1099511628211ull;
        h ^= h >> 29;
    }
    return h;
}
/* fps60=1: every picture has one between it and the last. Its commands are the picture's own but for the constants of the
   vertex programs below 24 and the place of the display's buffer; what else differs is a mistake. */
static uint32_t *sSpare, sRing; /* the copy; the pictures' commands one after the other: the last ones are read again */
uint32_t *Port_Ps3VideoSpare(uint32_t *offset) {
    if (sSpare == NULL && Port_Setting("fps60", 0)) {
        sSpare = rsxMemalign(128, 1 << 20);
        sGcm.begin = sGcm.current = sRing = (uint32_t)(uintptr_t)rsxMemalign(128, 8 << 20);
        sGcm.end = sRing + (8 << 20);
        *offset = (uint32_t)(uintptr_t)sSpare;
    }
    return sSpare;
}
static int sBetween;
int Port_Ps3VideoBetween(uint32_t *offset) {
    sBetween = offset != NULL;
    if (sBetween) {
        *offset = 0x123456;
    }
    return sBetween;
}
static void check_between(unsigned picture) {
    const uint32_t *a = (const uint32_t *)(uintptr_t)sGcm.begin, *end = (const uint32_t *)(uintptr_t)sGcm.current, *b = sSpare;
    uint32_t changed = 0, places = 0, wrong = 0, i;

    while (a < end && (*b != 0x20000 || *a == *b)) { /* the return */
        uint32_t n = *a >> 18 & 0x7FF, method = *a & 0xFFFF;

        wrong += *a++ != *b++;
        for (i = 0; i < n; i++, a++, b++) {
            if (*a != *b) {
                if (method == 0x1EFC && i != 0 && a[-(int)i] < 24) { changed++; }
                else if (method == 0x208 && i == 2 && *b == 0x123456) { places++; }
                else { wrong++; }
            }
        }
    }
    fprintf(stderr, "between %u: %u words, %u constants changed, %u buffers, %u wrong, %016llx\n", picture, (unsigned)(b - sSpare), changed, places, wrong,
            (unsigned long long)hash(0, (uint64_t *)sSpare, (uint32_t)(b - sSpare) * 4));
}
/* test_pictures=N: each picture's commands to the log as a number, and every N pictures all of the RSX's memory */
void Port_Ps3VideoEndRsx(void) {
    static int every = -1;
    static unsigned pictures;
    uint64_t h = 0;
    int i;
    if (every < 0) {
        every = Port_Setting("test_pictures", 0);
    }
    if (every > 0) {
        fprintf(stderr, "picture %u: %u bytes of commands %016llx\n", pictures, sGcm.current - sGcm.begin,
                (unsigned long long)hash(0, (uint64_t *)(uintptr_t)sGcm.begin, sGcm.current - sGcm.begin));
        if (++pictures % (unsigned)every == 0) {
            for (i = 0; sRsxMemory[i].size != 0; i++) {
                h = hash(h, sRsxMemory[i].at, sRsxMemory[i].size);
            }
            fprintf(stderr, "picture %u: memory %016llx\n", pictures, (unsigned long long)h);
        }
        if (sBetween) {
            check_between(pictures);
        }
    }
    if (sSpare != NULL) {
        sGcm.begin = sGcm.end - sGcm.current > 4 << 20 ? sGcm.current : sRing;
        sBetween = 0;
    }
    sGcm.current = sGcm.begin;
}
uint32_t Port_Ps3VideoFinish(void) { return 0; }
void rsxFlushBuffer(void *context) {}

/* the drawing's thread. test_draw_late=1: there is none, and a list is drawn when the game waits for it, the latest
   there is; with draw_thread=0 it is drawn at once. What comes out the same both ways does not depend on when. */
static void (*sList)(void);
static sem_t sGo, sDone;
static volatile int sBusy;
static int sPosted, sLate;
static __thread int sDrawing;
static void *draw_thread(void *arg) {
    sDrawing = 1;
    for (;;) {
        sem_wait(&sGo);
        sList();
        __atomic_store_n(&sBusy, 0, __ATOMIC_RELEASE);
        sem_post(&sDone);
    }
}
int Port_DrawStart(void (*list)(void)) {
    pthread_t t;
    sList = list;
    sLate = Port_Setting("test_draw_late", 0);
    sem_init(&sGo, 0, 0);
    sem_init(&sDone, 0, 0);
    return sLate || pthread_create(&t, NULL, draw_thread, NULL) == 0;
}
void Port_DrawPost(void) {
    Port_DrawWait(); /* (it takes the last one's sDone, too) */
    sBusy = sPosted = 1;
    if (!sLate) {
        sem_post(&sGo);
    }
}
void Port_DrawWait(void) {
    if (sPosted) {
        sPosted = 0;
        if (sLate) {
            double was;
            sDrawing = 1;
            __asm__ volatile("mffs %0\n\tmtfsb0 31" : "=f"(was)); /* a thread rounds to nearest, the game does not */
            sList();
            __asm__ volatile("mtfsf 0xff,%0" : : "f"(was));
            sBusy = sDrawing = 0;
        } else {
            sem_wait(&sDone);
        }
    }
}
int Port_DrawBusy(void) { return __atomic_load_n(&sBusy, __ATOMIC_ACQUIRE); }
int Port_OnDrawThread(void) { return sDrawing; }
void *Port_DrawReent(void) { return NULL; } /* (ps3memory.c) */

/* a sound port nobody mixes for: the files are read, for the length of the voices the game waits for */
extern int Port_AfsLookup(const char *path, char *host, int size, long *base, long *length); /* plat_file.c */
int Port_AudioStart(void) { return 1; }
void Port_AudioLock(void) {}
void Port_AudioUnlock(void) {}
PortLoad *Port_LoadStart(const char *path) {
    char host[600];
    long base = 0, size = 0;
    PortLoad *l = calloc(1, sizeof(*l));
    FILE *f = fopen(Port_AfsLookup(path, host, sizeof(host), &base, &size) ? host : path, "rb");
    if (f == NULL) {
        return NULL;
    }
    if (size == 0) {
        fseek(f, 0, SEEK_END);
        size = ftell(f);
    }
    fseek(f, base, SEEK_SET);
    l->buf = malloc(size);
    l->size = l->got = fread(l->buf, 1, size, f);
    fclose(f);
    return l;
}
PortLoad *Port_LoadInto(const char *host, uint32_t base, uint32_t size, void *buf) { /* at once: a list that has what was there shows it */
    PortLoad *l = calloc(1, sizeof(*l));
    FILE *f = fopen(host, "rb");
    l->into = 1;
    fseek(f, base, SEEK_SET);
    fread(buf, 1, size, f);
    fclose(f);
    return l;
}
int Port_LoadDone(const PortLoad *load) { return 1; }
void Port_LoadNap(void) {}
void Port_LoadDrop(PortLoad *load) {
    if (load != NULL) {
        free(load->buf); /* (none of one into the game's memory) */
        free(load);
    }
}

/* ---- where the fight's time goes, sampled: address and return address, a pair a line, in the file PROFILE names */
static const char *sProfile;
static uint64_t (*sSamples)[2];
static volatile unsigned sSampled;
enum { SAMPLES = 1 << 20 };
static void sample(int sig, siginfo_t *info, void *context) {
    ucontext_t *c = context;
    if (sSampled < SAMPLES) {
        sSamples[sSampled][0] = c->uc_mcontext.gp_regs[32];
        sSamples[sSampled++][1] = c->uc_mcontext.gp_regs[36];
    }
}
static void profile_write(void) {
    FILE *f = fopen(sProfile, "w");
    unsigned i;
    for (i = 0; f != NULL && i < sSampled; i++) {
        fprintf(f, "%llx %llx\n", (unsigned long long)sSamples[i][0], (unsigned long long)sSamples[i][1]);
    }
}
static void profile_start(void) {
    struct sigaction a = {0};
    struct itimerval t = {{0, 1000}, {0, 1000}};
    sSamples = malloc(SAMPLES * sizeof(*sSamples));
    a.sa_sigaction = sample;
    a.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGPROF, &a, NULL);
    setitimer(ITIMER_PROF, &t, NULL);
    atexit(profile_write);
}

/* ---- the float unit's sticky flags, blank by blank */
static const struct { const char *name; uint32_t bit; } kFlags[] = {
    {"overflow", 1u << 28}, {"underflow", 1u << 27}, {"division by zero", 1u << 26}, {"NaN operand", 1u << 24},
    {"infinity - infinity", 1u << 23}, {"infinity / infinity", 1u << 22}, {"0 / 0", 1u << 21},
    {"infinity * 0", 1u << 20}, {"comparison with NaN", 1u << 19}, {"invalid conversion", 1u << 8}};
static unsigned sBlanks, sRaised[sizeof(kFlags) / sizeof(kFlags[0])];
extern uint32_t gBtlSeq; /* the game's */
extern int BtlSeq_GetState(void);
extern void __real_Port_StateTraceBlank(void);
extern int gsSkipFrame; /* ps3compat.c */
extern void __real_GsDraw_FrameSkipTick(int blanks);
void __wrap_GsDraw_FrameSkipTick(int blanks) { /* only the fight's pictures: the films before it are drawn by the processor */
    __real_GsDraw_FrameSkipTick(blanks);
    if (sSampled >= 60000) { /* a minute of the processor's says enough */
        exit(0);
    }
    if (gBtlSeq == 0 || BtlSeq_GetState() != 3) {
        gsSkipFrame = 1;
    }
}
/* test_stack=1: what is under the stack becomes NaN at each blank, 2: zeros. The fight must be the same with both: if it
   is not, something reads a variable nobody wrote, which the PS2 forgave (it has no NaN). */
static __attribute__((noinline)) void foul_stack(void) {
    static int how = -1;
    volatile uint32_t under[32768];
    unsigned i;
    if (how < 0) {
        how = Port_Setting("test_stack", 0);
    }
    for (i = 0; how > 0 && i < sizeof(under) / sizeof(under[0]); i++) {
        under[i] = how == 1 ? 0x7FC01234 : 0;
    }
}
void __wrap_Port_StateTraceBlank(void) {
    union { double d; uint64_t u; } v, clear;
    unsigned i;
    __asm__ volatile("mffs %0" : "=f"(v.d));
    for (i = 0; i < sizeof(kFlags) / sizeof(kFlags[0]); i++) {
        sRaised[i] += (v.u & kFlags[i].bit) != 0;
    }
    clear.u = v.u & 0xFF; /* the rounding and the enables stay */
    __asm__ volatile("mtfsf 255,%0" : : "f"(clear.d));
    sBlanks++;
    if (sProfile != NULL && sSamples == NULL && gBtlSeq != 0 && BtlSeq_GetState() == 3) {
        profile_start();
    }
    __real_Port_StateTraceBlank();
    foul_stack();
}
/* From a step's pad read to its list being handed over, by the clock above: only what the game waits for in between. */
extern int __real_scePad2Read(int socket, unsigned char *data);
extern void __real_sceGsSwapDBuff(void *db, int id);
static uint64_t sReadAt, sWaited;
static unsigned sHandedOver;
int __wrap_scePad2Read(int socket, unsigned char *data) {
    int n = __real_scePad2Read(socket, data);
    if (socket == 0) {
        sReadAt = sNow;
    }
    return n;
}
void __wrap_sceGsSwapDBuff(void *db, int id) {
    if (sReadAt != 0) {
        sWaited += sNow - sReadAt;
        sHandedOver++;
    }
    __real_sceGsSwapDBuff(db, id);
}
static void report(void) {
    union { double d; uint64_t u; } v;
    unsigned i;
    __asm__ volatile("mffs %0" : "=f"(v.d));
    fprintf(stderr, "float: rounding mode %u, %u blanks", (unsigned)v.u & 3, sBlanks);
    for (i = 0; i < sizeof(kFlags) / sizeof(kFlags[0]); i++) {
        fprintf(stderr, "; %s %u", kFlags[i].name, sRaised[i]);
    }
    fprintf(stderr, "\n");
    if (sHandedOver != 0) {
        fprintf(stderr, "lag: %u steps, %llu us from the pads to the list\n", sHandedOver, (unsigned long long)(sWaited / sHandedOver / 1000));
    }
}

static void crash(int sig, siginfo_t *info, void *context) { /* the addresses are fight.map's */
    ucontext_t *c = context;
    fprintf(stderr, "signal %d at %llx (called from %llx), address %p\n", sig, (unsigned long long)c->uc_mcontext.gp_regs[32],
            (unsigned long long)c->uc_mcontext.gp_regs[36], info->si_addr);
    _exit(3);
}

extern int Port_GameEnter(int argc, char **argv);
/* Before plat_mem.c's constructor, which loads the tables (on the console main_ps3.c has to call it). */
__attribute__((constructor(101))) static void start(int argc, char **argv) {
    extern char **environ;
    struct sigaction bad = {0};
    char **e;
    int i;

    bad.sa_sigaction = crash;
    bad.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &bad, NULL);
    sigaction(SIGILL, &bad, NULL);
    mallopt(M_MMAP_MAX, 0); /* the game keeps addresses in 32 bits */
    mallopt(M_ARENA_MAX, 1);
    sReent.in = stdin, sReent.out = stdout, sReent.errfile = stderr;
    for (i = 0; i < 256; i++) {
        sCtype[i + 1] = (i - 'A' < 26u ? 1 : 0) | (i - 'a' < 26u ? 2 : 0) | (i - '0' < 10u ? 4 : 0) |
                        (i == ' ' || i - 9 < 5u ? 8 : 0) | (((i | 32) - 'a' < 6u) ? 0100 : 0);
    }
    sFolder = argv[1], sDisc = argv[2];
    setenv("BT3_DATA", sDisc, 1); /* (ps3compat.c's) */
    setenv("BT3_SOUND_TICKS", "1", 1); /* a voice lasts its blanks, as in the PC's reference runs */
    atexit(report);
    for (e = environ; *e != NULL; e++) { /* getenv is the program's own */
        if (strncmp(*e, "PROFILE=", 8) == 0) {
            sProfile = *e + 8;
        }
    }
}
extern int GsGpu_Init(void); /* gs_rsx3d.c */
int __wrap_main(int argc, char **argv) { GsGpu_Init(); return Port_GameEnter(argc, argv); }
