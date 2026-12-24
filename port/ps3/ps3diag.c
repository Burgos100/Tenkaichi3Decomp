/*
 * The console test's log (test_console_log=1, which the folder and the package for a console come with). Nobody can
 * look into a console after a run, so a small file of its own for every run, BT3_REGISTRO/registro_001.txt, 002...
 * on the USB drive (Port_LogPath), says how far the program got and how it ran:
 *   - a line for each stage and scene, closed on the drive before the game goes on, so that it outlives a hang;
 *   - a line for each stretch of one scene, every STRETCH_S at the most: the picture's time and its parts, what the
 *     sound and the reading took, the memory; and a second one with the drawing's own parts, for a step whose picture
 *     is drawn and for one whose picture is skipped;
 *   - a line for each menu picture of more than LATE_NS, SLOW_LINES at the most: what the game's thread did in it;
 *   - if the game stands still for STALL_S: the last file it read and the last it printed.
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
#include "ps3_config.h"
#include "ps3diag.h"
#include "ps3panel.h"
#include "ps3parts.h"

#define STALL_S 8
#define STRETCH_S 20
#define LATE_NS 36000000u
#define SLOW_LINES 60

extern int Port_Setting(const char *name, int def); /* plat_settings.c */
extern int gRsx3dHeight;
extern uint32_t gRsx3dSize[2], gRsx3dSteps[3]; /* gs_rsx3d.c */
extern unsigned Port_HeapUsedKb(void);              /* ps3memory.c */
extern void Port_AudioStats(unsigned *late, unsigned *worstUs); /* ps3audio.c */
extern unsigned gPortVBlanks;     /* plat_stub.c */
extern unsigned gPortSkipped;     /* ps3compat.c */
extern unsigned gPortOversleepUs; /* ps3time.c */
extern int gPortMenuMode;
extern uint32_t gBtlSeq; /* the game's */
extern int BtlSeq_GetState(void);
extern int Battle_IsSplitScreen(void);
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

/* The menus' slow pictures, written down by the game's thread and put in the log by the log's. */
static struct { uint64_t at; unsigned skipped, rest, list, held, slept, reads, kb, readUs, part[PARTS]; char file[32]; } sSlow[SLOW_LINES];
static volatile unsigned sSlowCount;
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

/* A step's drawing in microseconds and its parts, since the last call. */
static void put_parts(int skipped, char *text, size_t size) {
    static const char *const kName[PART_WAIT] = {"VIF", "programas VU", "GIF", "subidas", "resumen", "texturas", "estado", "constantes", "vertices", "RSX", "intermedia"};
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
        at += (unsigned)snprintf(text + at, size - at, "%s %s %u", i == 0 ? "" : " +", kName[i], us[i]);
    }
}

/* What a step that was drawn had, since the last call. */
static void put_counts(void) {
    static uint32_t before[COUNTS];
    static uint64_t lists;
    uint32_t n[COUNTS], d = (uint32_t)(sLists[0] - lists), i;

    lists += d;
    for (i = 0; i < COUNTS; i++) {
        n[i] = (gListCount[i] - before[i]) / (d != 0 && i != COUNT_MADE && i != COUNT_MOVED && i != COUNT_BETWEEN ? d : 1);
        before[i] = gListCount[i];
    }
    put("  por paso dibujado: %u dibujos, %u vertices nuevos, %u KB de ordenes, %u estados calculados; modelos: %u ya en video, "
        "%u KB comprobados, %u tiras sueltas; %u puestos en video y %u cambiados sin carga en todo el tramo; %u imagenes intermedias en %u pasos",
        n[COUNT_DRAWS], n[COUNT_VERTS], n[COUNT_WORDS] / 256, n[COUNT_STATES], n[COUNT_MESHES], n[COUNT_SUMMED] / 1024, n[COUNT_STRIPS], n[COUNT_MADE], n[COUNT_MOVED], n[COUNT_BETWEEN], d);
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
    static const char *const kName[8] = {"tile", "swizzle", "clear", "short", "smooth", "SIN TEXTURAS", "SIN MEZCLA", "UN PIXEL"};
    size_t at = 0;
    int i;

    snprintf(text, size, "nada");
    for (i = 0; i < 8; i++) {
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
}

static void put_slow(void) {
    static unsigned done;

    for (; done < __atomic_load_n(&sSlowCount, __ATOMIC_ACQUIRE); done++) {
        unsigned *p = sSlow[done].part, i, all = sSlow[done].rest + sSlow[done].held + sSlow[done].slept;
        uint64_t hz = sysGetTimebaseFrequency();
        unsigned us[PARTS], ms = (unsigned)((sSlow[done].at - sStart) / 1000);

        for (i = 0; i < PARTS; i++) {
            us[i] = (unsigned)((uint64_t)p[i] * 1000000u / hz);
        }
        put("  imagen lenta de menu, %u.%03u%s: %u us = logica %u (de ella lectura %u: %u veces, %u KB, %s) + espera al dibujo %u + "
            "espera %u; dibujo %u (VIF %u, GIF %u, subidas %u, resumen %u, texturas %u, RSX %u, pantalla %u)",
            ms / 1000, ms % 1000, sSlow[done].skipped ? " (saltada)" : "", all, sSlow[done].rest, sSlow[done].readUs, sSlow[done].reads,
            sSlow[done].kb, sSlow[done].file, sSlow[done].held, sSlow[done].slept, sSlow[done].list, us[PART_VIF] + us[PART_VU], us[PART_GIF],
            us[PART_UPLOAD], us[PART_HASH], us[PART_TEXTURE], us[PART_RSX], us[PART_WAIT]);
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
        } else if (++still == STALL_S) {
            put("PARADO desde hace %u s (refresco %u); ultimo archivo %s, memoria libre %u KB", still, blank, gPortLastFile, free_kb());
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

static void closing(void) {
    static int times;
    if (times++ == 0) {
        put("el juego termina");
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
    int m = gPortMenuMode, b = gBtlSeq != 0 ? BtlSeq_GetState() : -1;

    if (sOn && (m != menu || b != battle)) {
        menu = sMenu = m;
        battle = sBattle = b;
        sSplit = b >= 0 && Battle_IsSplitScreen();
        sScenes++;
        put("escena: %s, combate en fase %d; memoria libre %u KB, monton C %u KB, ultimo archivo %s", m ? "menus" : "juego", b, free_kb(),
            Port_HeapUsedKb(), gPortLastFile);
    }
}

void Port_DiagPanel(const char *setting, int on) {
    put("panel: %s, %d", setting, on);
    sScenes++;
}

/* Before a step's list is handed over: the times since the one before it was, which are all of that one's. */
void Port_DiagFrame(unsigned long long listNs, unsigned long long heldNs, unsigned long long sleptNs, unsigned long long restNs) {
    unsigned long long all = heldNs + sleptNs + restNs;

    sListNs += listNs;
    sHeldNs += heldNs;
    sSleptNs += sleptNs;
    sRestNs += restNs;
    sFrames++;
    if (all > LATE_NS) {
        sLate++;
        if (sMenu && sSlowCount < SLOW_LINES) {
            unsigned n = sSlowCount, i;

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
            __atomic_store_n(&sSlowCount, n + 1, __ATOMIC_RELEASE);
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
