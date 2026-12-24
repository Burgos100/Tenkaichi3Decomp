/*
 * The console test's log (test_console_log=1, which the folder and the package for a console come with). Nobody can
 * look into a console after a run, so a small file of its own for every run, BT3_REGISTRO/registro_001.txt, 002...
 * on the USB drive (Port_LogPath), says how far the program got and how it ran:
 *   - a line for each stage and scene, closed on the drive before the game goes on, so that it outlives a hang;
 *   - a line for each stretch of one scene, every STRETCH_S at the most: the picture's time and its parts, what the
 *     sound and the reading took, the memory; and a second one with the drawing's own parts, for a step whose picture
 *     is drawn and for one whose picture is skipped;
 *   - a line for each menu picture of more than LATE_NS, SLOW_LINES at the most, and for SLOW_FIGHT of a fight's in each
 *     stretch: what the game's thread did in it;
 *   - who fights and where, and each change of the scene's size that nobody asked for (scene_height=0);
 *   - after each fight and at the end, a line for each way of drawing that was used: the pictures on the screen a second
 *     and how the RSX's times are spread;
 *   - if the game stands still for STALL_S, and again after twice that: the last file it read, the last it printed, and
 *     where the drawing and the RSX are.
 * It is written with LV2's own calls: the C library's locks are the game thread's.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/reent.h>
#include <sys/file.h>
#include <sys/systime.h>
#include <sys/thread.h>
#include <ppu-lv2.h>
#include <rsx/rsx.h>
#include "ps3_config.h"
#include "ps3auto.h"
#include "ps3diag.h"
#include "ps3panel.h"
#include "ps3parts.h"

#define STALL_S 8
#define STRETCH_S 20
#define LATE_NS 36000000u
#define SLOW_LINES 60
#define SLOW_FIGHT 4
#define SLOW_RING 64
#define FIGHT 3 /* BtlSeq_GetState: they fight */
#define SPREAD 100

extern int Port_Setting(const char *name, int def); /* plat_settings.c */
extern int gRsx3dHeight;
extern uint32_t gRsx3dSize[2], gRsx3dSteps[3]; /* gs_rsx3d.c */
extern unsigned GsGpu_Broken(void);
extern unsigned Port_HeapUsedKb(void);              /* ps3memory.c */
extern void Port_AudioStats(unsigned *late, unsigned *worstUs); /* ps3audio.c */
extern unsigned gPortVBlanks;     /* plat_stub.c */
extern unsigned gPortSkipped;     /* ps3compat.c */
extern unsigned gPortOversleepUs; /* ps3time.c */
extern int gPortMenuMode;
extern uint32_t gBtlSeq; /* the game's */
extern int BtlSeq_GetState(void);
extern int Battle_IsSplitScreen(void);
extern int BtlStage_GetId(void);
extern struct { int chara, costume, variant; } *BattleSide_GetMember(int side, int index);
extern void Port_Ps3VideoTimes(uint64_t *waitNs, uint64_t *rsxNs, uint32_t *pictures); /* ps3video.c */

const char *volatile gPortLastFile = "-"; /* plat_fcache.c */

static int sOn, sLock;
static char sPath[256];
static uint64_t sStart;
static char sTail[1024]; /* the last the game printed, a ring */
static unsigned sTailAt;

/* Totals since the start, each written by one thread and only read by the log's. */
static volatile uint64_t sFrames, sListNs, sHeldNs, sSleptNs, sRestNs, sReads, sReadBytes, sReadUs;
static unsigned sWorstFrameNs, sWorstReadUs; /* of the stretch */
static volatile unsigned sLate; /* pictures that took more than the two blanks of a fight's */
static volatile unsigned sScenes; /* scenes so far; what the present one is: */
static int sMenu, sBattle = -1, sSplit;

/* The lists' parts (ps3parts.h), of the drawn ones and of the skipped ones, and how many there were. */
uint64_t gListPart[PARTS], gListPartAt;
uint32_t gListCount[COUNTS], gRsxSecDraws[SECS];
int gListPartNow = PART_NONE;
static volatile uint64_t sPart[2][PARTS], sLists[2];

static const char *const kPart[PARTS] = {"VIF", "programas VU", "GIF", "subidas", "resumen", "texturas", "estado", "constantes", "vertices", "RSX", "intermedia", "pantalla", "nada"};

/* The slow pictures, written down by the game's thread and put in the log by the log's. */
static struct { uint64_t at; unsigned menu, chip, lines, skipped, rest, list, held, slept, reads, kb, readUs, part[PARTS]; char file[32]; } sSlow[SLOW_RING];
static volatile unsigned sSlowCount, sSlowFight; /* (of a fight: in this stretch) */

/* The steps by their time and by the RSX's, in ms; and the fights', by what they were drawn with (kind_of). */
static volatile uint32_t sSpread[2][SPREAD];
static struct { uint64_t ns, chipNs; uint32_t steps, shown, late, chip[SPREAD]; } sKind[24];
static struct { uint64_t at; unsigned from, to, us, times[2]; } sSizes[32]; /* a ring: Port_DiagSize */
static volatile unsigned sSizeCount;
static unsigned sGameReads, sGameReadBytes, sGameReadUs; /* the game's thread's, of the present picture */
static char sGameReadFile[32], sOpened[32]; /* (ends of paths) */
static uint64_t sListWas[PARTS]; /* the parts of the last list that was drawn */
static int sSkippedWas;

static unsigned free_kb(void) {
    struct { u32 total, available; } memory = {0, 0};
    lv2syscall1(352, (u64)&memory); /* sys_memory_get_user_memory_size */
    return memory.available / 1024;
}

static void put(const char *format, ...) {
    char text[1400];
    unsigned ms = (unsigned)((sysGetSystemTime() - sStart) / 1000);
    int n;
    s32 fd;
    u64 done;
    va_list ap;

    if (!sOn) {
        return;
    }
    n = snprintf(text, sizeof(text), "%5u.%03u  ", ms / 1000, ms % 1000);
    va_start(ap, format);
    n += vsnprintf(text + n, sizeof(text) - 2 - (size_t)n, format, ap);
    va_end(ap);
    if (n > (int)sizeof(text) - 3) {
        n = (int)sizeof(text) - 3;
    }
    text[n++] = '\r';
    text[n++] = '\n';
    while (__sync_lock_test_and_set(&sLock, 1)) {
        sysUsleep(500);
    }
    if (sysLv2FsOpen(sPath, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_APPEND, &fd, 0666, NULL, 0) == 0) {
        sysLv2FsWrite(fd, text, (u64)n, &done);
        sysLv2FsFsync(fd);
        sysLv2FsClose(fd);
    }
    __sync_lock_release(&sLock);
}

static _READ_WRITE_RETURN_TYPE tail_write(struct _reent *reent, void *cookie, const char *text, int size) {
    int i;
    (void)reent;
    (void)cookie;
    for (i = 0; i < size; i++) {
        sTail[sTailAt++ % sizeof(sTail)] = text[i];
    }
    return size;
}

static void put_tail(void) {
    char text[sizeof(sTail) + 1];
    unsigned at = sTailAt, n = at < sizeof(sTail) ? at : (unsigned)sizeof(sTail), i;

    for (i = 0; i < n; i++) {
        char c = sTail[(at - n + i) % sizeof(sTail)];
        text[i] = c == '\n' ? '|' : c >= ' ' && c <= '~' ? c : '?';
    }
    text[n] = '\0';
    put("ultimos mensajes: %s", text);
}

/* The ms that `percent` of the steps do not go over. */
static unsigned spread(const uint32_t *n, unsigned percent) {
    uint64_t all = 0, at = 0;
    unsigned i;

    for (i = 0; i < SPREAD; i++) {
        all += n[i];
    }
    for (i = 0; i < SPREAD - 1 && (at += n[i]) * 100 < all * percent; i++) {
    }
    return i + 1;
}

static void put_spread(void) {
    static uint32_t before[2][SPREAD];
    uint32_t n[2][SPREAD];
    unsigned i, k;

    for (k = 0; k < 2; k++) {
        for (i = 0; i < SPREAD; i++) {
            uint32_t now = sSpread[k][i];
            n[k][i] = now - before[k][i];
            before[k][i] = now;
        }
    }
    put("  reparto, en ms que no pasan la mitad, 90 y 99 de cada 100 pasos: paso entero %u, %u y %u; chip %u, %u y %u", spread(n[0], 50), spread(n[0], 90),
        spread(n[0], 99), spread(n[1], 50), spread(n[1], 90), spread(n[1], 99));
}

static unsigned kind_of(void) {
    unsigned lines = gRsx3dSize[1];
    return (lines > 576 ? 2u : lines > 448 ? 1u : 0u) * 8 + (gPanelFps60 != 0) * 4u + ((gRsxOptions & RSX_SMOOTH) != 0) * 2u + (sSplit != 0);
}

/* All the fights until now. */
static void put_kinds(void) {
    static const char *const kLines[3] = {"448", "576", "720"};
    unsigned i;

    for (i = 0; i < sizeof(sKind) / sizeof(sKind[0]); i++) {
        uint32_t n = sKind[i].steps;
        unsigned ms = (unsigned)(sKind[i].ns / 1000000u), rate = ms != 0 ? (unsigned)(sKind[i].shown * 10000ull / ms) : 0, chip = (unsigned)(sKind[i].chipNs / 100000u / (n != 0 ? n : 1));

        if (n >= 30) {
            put("RESUMEN del combate%s a %s lineas, 60 fps %s, bordes suaves %s: %u s, %u.%u imagenes por segundo en pantalla, %u de cada 100 pasos tarde; "
                "chip por paso %u.%u ms de media, 90 de cada 100 en menos de %u y 99 en menos de %u", i & 1 ? " a pantalla dividida" : "", kLines[i / 8], i & 4 ? "si" : "no",
                i & 2 ? "si" : "no", ms / 1000, rate / 10, rate % 10, sKind[i].late * 100 / n, chip / 10, chip % 10, spread(sKind[i].chip, 90), spread(sKind[i].chip, 99));
        }
    }
}

static void put_sizes(void) {
    static unsigned done;

    for (; done < __atomic_load_n(&sSizeCount, __ATOMIC_ACQUIRE); done++) {
        unsigned i = done % 32, ms = (unsigned)((sSizes[i].at - sStart) / 1000);
        put("tamano automatico, %u.%03u: de %u a %u lineas; el chip pedia %u us con su margen (caben %u); calcula que 576 cuesta %u y 720 %u de cada 100 del anterior",
            ms / 1000, ms % 1000, sSizes[i].from, sSizes[i].to, sSizes[i].us, AUTO_LIMIT, sSizes[i].times[0], sSizes[i].times[1]);
    }
}

static int heat(int of, u32 *value) {
    lv2syscall2(383, (u64)of, (u64)value); /* sys_sm_get_temperature */
    return_to_user_prog(int);
}

/* The processor's and the RSX's temperature, where the system tells it. */
static void put_heat(void) {
    u32 cpu = 0, rsx = 0;

    if (heat(0, &cpu) == 0 && heat(1, &rsx) == 0 && cpu != 0) {
        put("  temperatura: procesador %u, chip grafico %u grados", cpu >> 24, rsx >> 24);
    }
}

/* A step's drawing in microseconds and its parts, since the last call. */
static void put_parts(int skipped, char *text, size_t size) {
    static uint64_t before[2][PARTS], lists[2];
    uint64_t n = sLists[skipped] - lists[skipped], d = (n != 0 ? n : 1) * sysGetTimebaseFrequency();
    unsigned us[PART_WAIT], all = 0, i, at;

    lists[skipped] += n;
    for (i = 0; i < PART_WAIT; i++) {
        uint64_t now = sPart[skipped][i];
        us[i] = (unsigned)((now - before[skipped][i]) * 1000000u / d);
        before[skipped][i] = now;
        all += us[i];
    }
    at = (unsigned)snprintf(text, size, "%u a %u us:", (unsigned)n, all);
    for (i = 0; i < PART_WAIT && at < size; i++) {
        at += (unsigned)snprintf(text + at, size - at, "%s %s %u", i == 0 ? "" : " +", kPart[i], us[i]);
    }
}

/* What a step that was drawn had, since the last call. */
static void put_counts(void) {
    extern uint32_t gVideoAlone[4]; /* ps3video.c */
    static uint32_t before[COUNTS], alone[4];
    static uint64_t lists;
    uint32_t n[COUNTS], d = (uint32_t)(sLists[0] - lists), i;

    lists += d;
    for (i = 0; i < COUNTS; i++) {
        n[i] = (gListCount[i] - before[i]) / (d != 0 && i != COUNT_MADE && i != COUNT_MOVED && i != COUNT_BETWEEN && i != COUNT_ROOM ? d : 1);
        before[i] = gListCount[i];
    }
    put("  por paso dibujado: %u dibujos, %u vertices nuevos, %u KB de ordenes, %u estados calculados; modelos: %u ya en video, "
        "%u KB comprobados, %u tiras sueltas; %u puestos en video y %u cambiados sin carga en todo el tramo; %u dibujos sin sitio; "
        "%u imagenes intermedias en %u pasos; sin ella: %u al empezar, %u en descanso, %u por atraso, %u por corte",
        n[COUNT_DRAWS], n[COUNT_VERTS], n[COUNT_WORDS] / 256, n[COUNT_STATES], n[COUNT_MESHES], n[COUNT_SUMMED] / 1024, n[COUNT_STRIPS], n[COUNT_MADE], n[COUNT_MOVED], n[COUNT_ROOM], n[COUNT_BETWEEN], d,
        gVideoAlone[0] - alone[0], gVideoAlone[1] - alone[1], gVideoAlone[2] - alone[2], gVideoAlone[3] - alone[3]);
    memcpy(alone, gVideoAlone, sizeof(alone));
}

/* Where the RSX's time for a picture went, and the pixels that passed the depth test, since the last call. */
static void put_sections(void) {
    static const char *const kName[SECS] = {"escenario", "luchadores", "sombras y paginas", "copias", "niebla", "contorno", "efectos y 2D", "ampliacion", "HUD", "sin ordenes"};
    static uint64_t ns[SECS], pixels[SECS], steps;
    static uint32_t before, draws[SECS];
    uint32_t drawn = (uint32_t)(sLists[0] - steps), d;
    uint32_t now = gRsxSecPictures, n = now - before, i, at = 0;
    char text[760];

    if (n == 0) {
        return;
    }
    for (i = 0; i < SECS; i++) {
        uint64_t t = gRsxSecNs[i], p = gRsxSecPixels[i];
        unsigned us = (unsigned)((t - ns[i]) / 1000u / n), kp = (unsigned)((p - pixels[i]) / 1000u / n);

        ns[i] = t;
        pixels[i] = p;
        d = (gRsxSecDraws[i] - draws[i]) / (drawn != 0 ? drawn : 1);
        draws[i] = gRsxSecDraws[i];
        at += at < sizeof(text) ? (uint32_t)snprintf(text + at, sizeof(text) - at, "%s %s %u us %u Kpx %u dib", i == 0 ? "" : " +", kName[i], us, kp, d) : 0;
    }
    before = now;
    steps = sLists[0];
    put("  chip por imagen (%u medidas):%s", n, text);
}

/* The names of RSX_* in `on`. */
static const char *options(int on, char *text, size_t size) {
    static const char *const kName[10] = {"tile", "swizzle", "clear", "short", "smooth", "SIN TEXTURAS", "SIN MEZCLA", "UN PIXEL", "halves", "low"};
    size_t at = 0;
    int i;

    snprintf(text, size, "nada");
    for (i = 0; i < 10; i++) {
        if ((on & (1 << i)) && at < size) {
            at += (size_t)snprintf(text + at, size - at, "%s%s", at != 0 ? "+" : "", kName[i]);
        }
    }
    return text;
}

/* What a stretch is drawn with, noted as it begins: by its end the panel has changed it. */
static void note(char *text, size_t size) {
    char on[80];

    snprintf(text, size, "%s; escena a %d lineas; 60 fps %s; efectos quitados %d", options(gRsxOptions, on, sizeof(on)), gRsx3dHeight,
             gPanelFps60 ? "si" : "no", gPanelFxOff);
}

static void stretch(const char *scene, const char *with, unsigned seconds, unsigned bestSecond) {
    static uint64_t frames, list, held, slept, rest, reads, bytes, us, waited, rsx;
    static uint32_t sizes[3];
    static unsigned skipped, lateBefore, slowBefore, picturesBefore;
    uint64_t n = sFrames - frames, d = n != 0 ? n * 100000u : ~0ull;
    uint64_t waitNs, rsxNs;
    uint32_t pictures;
    unsigned l = (unsigned)((sListNs - list) / d), h = (unsigned)((sHeldNs - held) / d), s = (unsigned)((sSleptNs - slept) / d), r = (unsigned)((sRestNs - rest) / d);
    unsigned worst = __atomic_exchange_n(&sWorstFrameNs, 0, __ATOMIC_RELAXED) / 100000u;
    unsigned worstRead = __atomic_exchange_n(&sWorstReadUs, 0, __ATOMIC_RELAXED);
    unsigned kb = (unsigned)((sReadBytes - bytes) / 1024), ms = (unsigned)((sReadUs - us) / 1000);
    unsigned late = 0, mixUs = 0, slow = sLate, w, g;
    char drawn[260], skippedOnes[260], no[80];

    Port_AudioStats(&late, &mixUs);
    Port_Ps3VideoTimes(&waitNs, &rsxNs, &pictures);
    w = (unsigned)((waitNs - waited) / d); /* (part of the list's time: the flip is waited for at its end) */
    g = (unsigned)((rsxNs - rsx) / 100000u / (pictures != picturesBefore ? pictures - picturesBefore : 1)); /* (the skipped have none) */
    w = w < l ? w : l;
    put("tramo de %s a %ux%u, %u s: %u imagenes, %u saltadas, %u de mas de 36 ms; ms por imagen %u.%u = logica %u.%u + espera al dibujo %u.%u + "
        "espera %u.%u, peor %u.%u; dibujo %u.%u + pantalla %u.%u; chip grafico %u.%u por imagen dibujada; "
        "sonido: %u atrasos, mezcla peor %u us; lectura: %u KB en %u ms y %u veces, mejor segundo %u KB, vez peor %u us; "
        "espera pasada de largo %u us; memoria libre %u KB, monton C %u KB; ultimo archivo %s",
        scene, gRsx3dSize[0], gRsx3dSize[1], seconds, (unsigned)n, gPortSkipped - skipped, slow - slowBefore, (h + s + r) / 10, (h + s + r) % 10, r / 10, r % 10,
        h / 10, h % 10, s / 10, s % 10, worst / 10, worst % 10, (l - w) / 10, (l - w) % 10, w / 10, w % 10, g / 10, g % 10, late - lateBefore, mixUs, kb, ms, (unsigned)(sReads - reads), bestSecond / 1024, worstRead,
        gPortOversleepUs, free_kb(), Port_HeapUsedKb(), gPortLastFile);
    put_spread();
    put_heat();
    put("  lo fijo en memoria de video: %x (0: bien)", GsGpu_Broken());
    put_parts(0, drawn, sizeof(drawn));
    put_parts(1, skippedOnes, sizeof(skippedOnes));
    put("  dibujo por paso: dibujados %s; saltados %s", drawn, skippedOnes);
    put_counts();
    put_sections();
    put("  opciones del chip: %s; rechazadas por el sistema: %s; imagenes a 448, 576 y 720 lineas: %u, %u y %u", with, options(gRsxRefused, no, sizeof(no)),
        gRsx3dSteps[0] - sizes[0], gRsx3dSteps[1] - sizes[1], gRsx3dSteps[2] - sizes[2]);
    memcpy(sizes, gRsx3dSteps, sizeof(sizes));
    frames += n;
    list = sListNs;
    held = sHeldNs;
    slept = sSleptNs;
    rest = sRestNs;
    reads = sReads;
    bytes = sReadBytes;
    us = sReadUs;
    skipped = gPortSkipped;
    lateBefore = late;
    slowBefore = slow;
    waited = waitNs;
    rsx = rsxNs;
    picturesBefore = pictures;
    sSlowFight = 0;
}

static void put_slow(void) {
    static unsigned done;

    for (; done < __atomic_load_n(&sSlowCount, __ATOMIC_ACQUIRE); done++) {
        unsigned at = done % SLOW_RING, *p = sSlow[at].part, i, all = sSlow[at].rest + sSlow[at].held + sSlow[at].slept;
        uint64_t hz = sysGetTimebaseFrequency();
        unsigned us[PARTS], ms = (unsigned)((sSlow[at].at - sStart) / 1000);

        for (i = 0; i < PARTS; i++) {
            us[i] = (unsigned)((uint64_t)p[i] * 1000000u / hz);
        }
        put("  imagen lenta de %s, %u.%03u%s: %u us = logica %u (de ella lectura %u: %u veces, %u KB, %s) + espera al dibujo %u + "
            "espera %u; dibujo %u (VIF %u, GIF %u, subidas %u, resumen %u, texturas %u, RSX %u, pantalla %u); chip en la ultima acabada %u us, a %u lineas",
            sSlow[at].menu ? "menu" : "combate", ms / 1000, ms % 1000, sSlow[at].skipped ? " (saltada)" : "", all, sSlow[at].rest, sSlow[at].readUs, sSlow[at].reads,
            sSlow[at].kb, sSlow[at].file, sSlow[at].held, sSlow[at].slept, sSlow[at].list, us[PART_VIF] + us[PART_VU], us[PART_GIF],
            us[PART_UPLOAD], us[PART_HASH], us[PART_TEXTURE], us[PART_RSX], us[PART_WAIT], sSlow[at].chip, sSlow[at].lines);
    }
}

static void watch(void *arg) {
    unsigned blank = 0, still = 0, second = 0, best = 0, scenes = 0;
    /* test_rsx_ab, what is turned over for a stretch: 1, smooth_edges; 2, what the time goes with (the picture is wrong).
       Not the tiles: the display would show a picture that was laid out the other way. */
    static const int kTurns[2][5] = {{0, RSX_SMOOTH, -1}, {0, RSX_NO_TEXTURE, RSX_NO_BLEND, RSX_ONE_PIXEL, -1}};
    int turns = Port_Setting("test_rsx_ab", 0), turn = 0;
    int ab = Port_Setting("test_scene_ab", 0); /* the scene at 448 and at 720 lines, a stretch each (gs_rsx3d.c scene_size) */
    unsigned longest = !ab && Port_Setting("test_bench", 0) > 0 ? 3600 : turns ? 10 : STRETCH_S; /* (its fights are compared whole) */
    uint64_t bytes = 0;
    char scene[48] = "arranque", with[160];

    (void)arg;
    sysUsleep(1000000);
    note(with, sizeof(with));
    for (;;) {
        sysUsleep(1000000);
        put_slow();
        put_sizes();
        if (sReadBytes - bytes > best) {
            best = (unsigned)(sReadBytes - bytes);
        }
        bytes = sReadBytes;
        if (gPortVBlanks != blank) {
            if (still >= STALL_S) {
                put("sigue, tras %u s parado", still);
            }
            blank = gPortVBlanks;
            still = 0;
        } else if (++still == STALL_S || still == 2 * STALL_S) {
            gcmControlRegister *chip = gcmGetControlRegister();
            put("PARADO desde hace %u s (refresco %u); ultimo archivo %s, memoria libre %u KB", still, blank, gPortLastFile, free_kb());
            put("  el dibujo esta en: %s, a %u lineas; ordenes del chip: escritas %08x, leidas %08x, referencia %08x", kPart[gListPartNow], gRsx3dSize[1],
                chip != NULL ? (unsigned)chip->put : 0, chip != NULL ? (unsigned)chip->get : 0, chip != NULL ? (unsigned)chip->ref : 0);
            put_tail();
        }
        second++;
        if (sScenes != scenes || second == longest) {
            stretch(scene, with, second, best);
            if (ab) {
                gRsx3dHeight = gRsx3dHeight > 448 ? 448 : 720;
            }
            if (turns) {
                int was = kTurns[turns > 1][turn];
                turn = kTurns[turns > 1][turn + 1] < 0 ? 0 : turn + 1;
                gRsxOptions ^= was ^ kTurns[turns > 1][turn];
            }
            note(with, sizeof(with));
            best = second = 0;
            scenes = sScenes;
            snprintf(scene, sizeof(scene), sMenu ? "menus" : sSplit ? "combate a pantalla dividida en fase %d" : "combate en fase %d", sBattle);
        }
    }
}

/* What the disc has, by size: a copy of 2.8 GB that stopped half way is the likeliest thing to go wrong. */
static void check_data(void) {
    static const struct { const char *name; u32 size; } files[] = {
        {"bt3-usa/SLUS_216.78", 2115684}, {"bt3-usa/BIN/DBZP.BIN", 563996}, {"bt3-usa/DATA/PZS3US0.AFS", 14336},
        {"bt3-usa/DATA/PZS3US1.AFS", 1462016000}, {"bt3-usa/DATA/PZS3US2.AFS", 1220337664},
        {"bt3-usa/DATA/ZS3USOP.PSS", 120569860}, {"bt3-usa/DATA/ZS3USOP.ADX", 5058058},
        {"bt3-usa/DATA/ZS3USED.PSS", 180191236}, {"bt3-usa/DATA/ZS3USED.ADX", 7560058}};
    unsigned i, bad = 0;
    sysFSStat st;

    for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        if (sysLv2FsStat(Port_GamePath(files[i].name), &st) != 0) {
            put("DATOS: falta %s", files[i].name);
            bad++;
        } else if (st.st_size != files[i].size) {
            put("DATOS: %s mide %llu, deberia medir %u", files[i].name, (unsigned long long)st.st_size, files[i].size);
            bad++;
        }
    }
    put("datos del disco: %u de %u archivos bien", i - bad, i);
}

/* bt3_settings.txt as it is, on one line. */
static void put_settings(void) {
    char text[1000];
    u64 n = 0, i, at = 0;
    s32 fd;

    if (sysLv2FsOpen(Port_WritePath("bt3_settings.txt"), SYS_O_RDONLY, &fd, 0, NULL, 0) != 0) {
        put("sin bt3_settings.txt propio");
        return;
    }
    if (sysLv2FsRead(fd, text, sizeof(text) - 1, &n) != 0) {
        n = 0;
    }
    sysLv2FsClose(fd);
    for (i = 0; i < n; i++) { /* what is not a letter is a space, and there is one at a time */
        char c = text[i] > ' ' && text[i] <= '~' ? text[i] : ' ';
        if (c != ' ' || (at != 0 && text[at - 1] != ' ')) {
            text[at++] = c;
        }
    }
    text[at] = '\0';
    put("ajustes: %s", text);
}

static void closing(void) {
    static int times;
    if (times++ == 0) {
        put("el juego termina");
        put_kinds();
        put_tail();
    } else {
        put("todo cerrado");
    }
}

void Port_DiagStart(const char *program) {
    sys_ppu_thread_t tid;
    sysFSStat st;
    char name[32];
    int i;

    if (Port_Setting("test_console_log", 0) == 0) {
        return;
    }
    for (i = 1; i < 1000; i++) {
        snprintf(name, sizeof(name), "registro_%03d.txt", i);
        snprintf(sPath, sizeof(sPath), "%s", Port_LogPath(name));
        if (sPath[0] == '\0') {
            return; /* nowhere to write */
        }
        if (sysLv2FsStat(sPath, &st) != 0) {
            break;
        }
    }
    sStart = sysGetSystemTime();
    sOn = 1;
    put("BT3 para PS3, compilado " __DATE__ " " __TIME__);
    put("programa %s; se escribe en %s", program != NULL ? program : "?", Port_WritePath(""));
    check_data();
    put_settings();
    if (Port_Setting("test_stderr_log", 0) == 0) {
        stderr->_write = tail_write;
    }
    atexit(closing); /* the last one to run; Port_DiagGame's is the first */
    if (sysThreadCreate(&tid, watch, NULL, 900, 0x4000, 0, "bt3_registro") != 0) {
        put("sin hilo de vigilancia");
    }
}

/* Every other exit handler is in place: this one runs first, before the screen and the sound are closed. */
void Port_DiagGame(void) {
    if (sOn) {
        atexit(closing);
    }
}

/* 1: written, and nothing else needs to be. */
int Port_DiagStage(const char *what) {
    put("%s; memoria libre %u KB, monton C %u KB", what, free_kb(), Port_HeapUsedKb());
    return sOn && !Port_Installed();
}

/* Once a blank, on the game's thread. */
void Port_DiagBlank(void) {
    static int menu = -1, battle = -2;
    int was, m = gPortMenuMode, b = gBtlSeq != 0 ? BtlSeq_GetState() : -1;

    if (sOn && (m != menu || b != battle)) {
        menu = sMenu = m;
        was = battle;
        battle = sBattle = b;
        sSplit = b >= 0 && Battle_IsSplitScreen();
        sScenes++;
        if (was == FIGHT) {
            put_kinds();
        }
        put("escena: %s, combate en fase %d; memoria libre %u KB, monton C %u KB, ultimo archivo %s", m ? "menus" : "juego", b, free_kb(),
            Port_HeapUsedKb(), gPortLastFile);
        if (b == FIGHT) {
            put("pelea: escenario %d, personaje %d (traje %d) contra %d (traje %d)%s", BtlStage_GetId(), BattleSide_GetMember(0, 0)->chara, BattleSide_GetMember(0, 0)->costume,
                BattleSide_GetMember(1, 0)->chara, BattleSide_GetMember(1, 0)->costume, sSplit ? ", pantalla dividida" : "");
        }
    }
}

/* The scene's size has changed by itself: `us`, what the RSX took by Auto_Step's count. On the drawing's thread: the log's writes it. */
void Port_DiagSize(unsigned from, unsigned to, unsigned us, const uint32_t times[2]) {
    unsigned n = sSizeCount, i = n % 32;

    sSizes[i].at = sysGetSystemTime();
    sSizes[i].from = from;
    sSizes[i].to = to;
    sSizes[i].us = us;
    sSizes[i].times[0] = times[0];
    sSizes[i].times[1] = times[1];
    __atomic_store_n(&sSizeCount, n + 1, __ATOMIC_RELEASE);
}

/* Counts a step, and gives what the RSX took for the last that it ended, in us. */
static unsigned count_step(uint64_t all) {
    static uint64_t rsxWas;
    static uint32_t stepsWas, betweenWas, lastUs;
    uint64_t waitNs, rsxNs;
    uint32_t steps, between = gListCount[COUNT_BETWEEN], ms = (uint32_t)(all / 1000000u);

    Port_Ps3VideoTimes(&waitNs, &rsxNs, &steps);
    if (steps != stepsWas) {
        lastUs = (uint32_t)((rsxNs - rsxWas) / 1000u / (steps - stepsWas));
        sSpread[1][lastUs / 1000 < SPREAD ? lastUs / 1000 : SPREAD - 1]++;
    }
    sSpread[0][ms < SPREAD ? ms : SPREAD - 1]++;
    if (sBattle == FIGHT && !sMenu) {
        unsigned k = kind_of();
        sKind[k].ns += all;
        sKind[k].chipNs += lastUs * 1000ull;
        sKind[k].steps++;
        sKind[k].shown += steps - stepsWas + (between - betweenWas);
        sKind[k].late += all > LATE_NS;
        sKind[k].chip[lastUs / 1000 < SPREAD ? lastUs / 1000 : SPREAD - 1]++;
    }
    rsxWas = rsxNs;
    stepsWas = steps;
    betweenWas = between;
    return lastUs;
}

void Port_DiagPanel(const char *setting, int on) {
    put("panel: %s, %d", setting, on);
    sScenes++;
}

void Port_DiagPhoto(int number) {
    put(number != 0 ? "foto %d" : "la foto no se pudo guardar", number);
    sScenes++; /* what the stretch had until here */
}

/* Before a step's list is handed over: the times since the one before it was, which are all of that one's. */
void Port_DiagFrame(unsigned long long listNs, unsigned long long heldNs, unsigned long long sleptNs, unsigned long long restNs) {
    static unsigned sSlowMenu;
    unsigned long long all = heldNs + sleptNs + restNs;
    unsigned chip = count_step(all);

    sListNs += listNs;
    sHeldNs += heldNs;
    sSleptNs += sleptNs;
    sRestNs += restNs;
    sFrames++;
    if (all > LATE_NS) {
        sLate++;
        if (sMenu ? sSlowMenu++ < SLOW_LINES : sBattle == FIGHT && sSlowFight++ < SLOW_FIGHT) {
            unsigned c = sSlowCount, n = c % SLOW_RING, i;

            sSlow[n].menu = (unsigned)sMenu;
            sSlow[n].chip = chip;
            sSlow[n].lines = gRsx3dSize[1];

            sSlow[n].at = sysGetSystemTime();
            sSlow[n].skipped = (unsigned)sSkippedWas;
            sSlow[n].rest = (unsigned)(restNs / 1000u);
            sSlow[n].list = (unsigned)(listNs / 1000u);
            sSlow[n].held = (unsigned)(heldNs / 1000u);
            sSlow[n].slept = (unsigned)(sleptNs / 1000u);
            sSlow[n].reads = sGameReads;
            sSlow[n].kb = sGameReadBytes / 1024;
            sSlow[n].readUs = sGameReadUs;
            snprintf(sSlow[n].file, sizeof(sSlow[n].file), "%s", sGameReadUs != 0 ? sGameReadFile : "-");
            for (i = 0; i < PARTS; i++) {
                sSlow[n].part[i] = (unsigned)sListWas[i];
            }
            __atomic_store_n(&sSlowCount, c + 1, __ATOMIC_RELEASE);
        }
    }
    sGameReads = sGameReadBytes = sGameReadUs = 0;
    if (all > sWorstFrameNs) {
        sWorstFrameNs = all < 4000000000ull ? (unsigned)all : 4000000000u;
    }
}

void Port_DiagList(int skipped) {
    int i;

    ListPart(PART_NONE);
    sSkippedWas = skipped;
    for (i = 0; i < PARTS; i++) {
        sListWas[i] = gListPart[i];
        sPart[skipped != 0][i] += gListPart[i];
        gListPart[i] = 0;
    }
    sLists[skipped != 0]++;
}

/* test_usb_ms=N (testing): from the first menu on, a read or an opening takes N ms and what 15 MB/s take at least, one at
   a time, as on a slow USB drive. */
static void usb_wait(uint64_t since, uint64_t bytes) {
    static uint64_t until; /* the drive is busy until then */
    static int ms = -1;
    uint64_t was, end, now;

    if (ms < 0) {
        ms = Port_Setting("test_usb_ms", 0);
    }
    if (ms == 0 || sScenes == 0) {
        return;
    }
    was = __atomic_load_n(&until, __ATOMIC_RELAXED);
    do {
        end = (was > since ? was : since) + (uint64_t)ms * 1000u + bytes / 15u;
    } while (!__atomic_compare_exchange_n(&until, &was, end, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    now = sysGetSystemTime();
    if (end > now) {
        sysUsleep(end - now);
    }
}

/* A read, or an opening (no bytes), that began at `since`; game: it kept the game's thread waiting. */
void Port_DiagRead(uint64_t bytes, uint64_t since, int game) {
    uint64_t us;

    usb_wait(since, bytes);
    us = sysGetSystemTime() - since;
    __sync_fetch_and_add(&sReads, 1); /* (the game's thread and the loader) */
    __sync_fetch_and_add(&sReadBytes, bytes);
    __sync_fetch_and_add(&sReadUs, us);
    if (us > sWorstReadUs) {
        sWorstReadUs = (unsigned)us;
    }
    if (game) {
        sGameReads++;
        sGameReadBytes += (unsigned)bytes;
        sGameReadUs += (unsigned)us;
        memcpy(sGameReadFile, sOpened, sizeof(sGameReadFile));
    }
}

/* The game's thread has waited since then for a file that the loader reads. */
void Port_DiagWait(uint64_t since) {
    sGameReadUs += (unsigned)(sysGetSystemTime() - since);
    snprintf(sGameReadFile, sizeof(sGameReadFile), "%s", gPortLastFile);
}

/* Everything the C library opens and reads goes through here (ps3link.py wraps it); only the game's thread uses it. */
extern _ssize_t __real___librt_read_r(struct _reent *reent, int fd, void *buffer, size_t size);
_ssize_t __wrap___librt_read_r(struct _reent *reent, int fd, void *buffer, size_t size) {
    uint64_t t = sysGetSystemTime();
    _ssize_t got = __real___librt_read_r(reent, fd, buffer, size);
    Port_DiagRead(got > 0 ? (uint64_t)got : 0, t, 1);
    return got;
}

extern int __real___librt_open_r(struct _reent *reent, const char *path, int flags, int mode);
int __wrap___librt_open_r(struct _reent *reent, const char *path, int flags, int mode) {
    uint64_t t = sysGetSystemTime();
    size_t n = strlen(path);
    int fd = __real___librt_open_r(reent, path, flags, mode);
    snprintf(sOpened, sizeof(sOpened), "%s", n < sizeof(sOpened) ? path : path + n + 1 - sizeof(sOpened));
    Port_DiagRead(0, t, 1);
    return fd;
}
