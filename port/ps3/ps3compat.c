#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include "ps3_config.h"
#include "ps3diag.h"
#include "../src/port_addr.h"

/* Early start-up diagnostics: a line appended to bootlog.txt (Port_WritePath). Unlike the stage trace this does not need
   bt3_settings.txt to exist, so it can show where a console launch stops before the game's settings are read.
   Low-level I/O on purpose: the first call is a constructor, before stdio has been used, and a console run has
   to leave its reason on the disc even when the C library is not ready yet. The first line of a run truncates
   the previous log. */
void Port_BootLog(const char *msg) {
    static int sStarted;
    int flags = O_WRONLY | O_CREAT | (sStarted ? O_APPEND : O_TRUNC);
    int fd = Port_DiagStage(msg != NULL ? msg : "(null)") ? -1 : open(Port_WritePath("bootlog.txt"), flags, 0666);
    if (fd >= 0) {
        const char *p = msg != NULL ? msg : "(null)";
        size_t left = strlen(p);
        while (left > 0) {
            ssize_t n = write(fd, p, left);
            if (n <= 0) {
                break;
            }
            p += n;
            left -= (size_t)n;
        }
        (void)write(fd, "\n", 1);
        close(fd);
        sStarted = 1;
    }
}

/* A synchronous copy of every stage trace: RPCS3's TTY log loses its buffered tail when the emulator
   crashes, so the last stage is only reliable if each line reaches the disc before the next call. */
static int sStageTraceFileStarted = 0;
static int sStageTraceFileEnabled = -1;
static void Port_StageTraceFile(const char *line) {
    int flags;
    if (sStageTraceFileEnabled < 0) {
        extern int Port_Setting(const char *name, int def);
        sStageTraceFileEnabled = Port_Setting("trace_file", 0) != 0;
    }
    if (!sStageTraceFileEnabled) return;
    flags = O_WRONLY | O_CREAT | (sStageTraceFileStarted ? O_APPEND : O_TRUNC);
    int fd = open(Port_WritePath("bt3trace.txt"), flags, 0666);
    if (fd >= 0) {
        write(fd, line, strlen(line));
        write(fd, "\n", 1);
        close(fd);
        sStageTraceFileStarted = 1;
    }
}

/* One flushed diagnostic line on the TTY; the game's init sequence calls it (src/main.c, PORT_PS3). */
void Port_StageTrace(const char *what) {
    char line[256];
    snprintf(line, sizeof(line), "bt3: %s", what != NULL ? what : "(null)");
    if (what != NULL && (strncmp(what, "movie: ", 7) == 0 || strncmp(what, "file not found", 14) == 0)) {
        Port_DiagStage(what); /* (src/sys/movie.c: the pictures left out; plat_fcache.c) */
    }
    fprintf(stderr, "%s\n", line);
    fflush(stderr);
    Port_StageTraceFile(line);
}
void Port_StageTracePtr(const char *what, const void *ptr) {
    char line[256];
    snprintf(line, sizeof(line), "bt3: %s=%p", what != NULL ? what : "(null)", ptr);
    fprintf(stderr, "%s\n", line);
    fflush(stderr);
    Port_StageTraceFile(line);
}
void Port_StageTraceInt(const char *what, long value) {
    char line[256];
    snprintf(line, sizeof(line), "bt3: %s=%ld", what != NULL ? what : "(null)", value);
    fprintf(stderr, "%s\n", line);
    fflush(stderr);
    Port_StageTraceFile(line);
}

/* PS3 has no process environment; newlib's getenv/setenv path uses a recursive lock that can spin\n   when its backing storage is touched during boot, so provide a tiny self-contained implementation. */
static char *sBt3DataEnv = NULL;
static int Port_IsBt3DataName(const char *name) {
    return name != NULL && name[0] == 'B' && name[1] == 'T' && name[2] == '3' && name[3] == '_' &&
           name[4] == 'D' && name[5] == 'A' && name[6] == 'T' && name[7] == 'A' && name[8] == '\0';
}
char *getenv(const char *name) {
    if (Port_IsBt3DataName(name)) return sBt3DataEnv;
    /* test_demo=1: voices and music end by the game's blanks, not the sound's clock (snd_adx.c, by_ticks), as in
       the PC run it is compared with */
    if (strcmp(name, "BT3_SOUND_TICKS") == 0) {
        extern int Port_Setting(const char *name, int def);
        return Port_Setting("test_demo", 0) != 0 ? "1" : NULL;
    }
    /* a roster run is after loads and crashes: its blanks do not wait for the display */
    if (strcmp(name, "BT3_UNCAPPED") == 0) {
        extern int Port_Setting(const char *name, int def);
        return Port_Setting("test_roster", 0) != 0 ? "1" : NULL;
    }
    return NULL;
}
int setenv(const char *name, const char *value, int overwrite) {
    (void)overwrite;
    if (Port_IsBt3DataName(name)) {
        free(sBt3DataEnv);
        sBt3DataEnv = (value != NULL) ? strdup(value) : NULL;
    }
    return 0;
}
/* plat_stub.c's per-blank progress meter (headless.c on PC): quiet on the console but for the test trace. */
void Port_Trace(unsigned vblanks) {
    extern void Port_StateTraceBlank(void); /* port/src/state_trace.c */
    (void)vblanks;
    Port_DiagBlank();
    Port_StateTraceBlank();
}
/*
 * Window event hooks have no work in the PSL1GHT build: the game reads its
 * controller through Port_PadRead and has no SDL keyboard/window overlay.
 * The rollback state tracker is also PC/online-only in this first PS3 build.
 */
void PortInput_Fresh(void) {}
void PortInput_Pump(void) {}
void Port_StateTouch(void *p, unsigned long n) { /* the port writes into the game's memory: a file's data */
    extern void Port_DrawTouch(uint32_t addr, uint32_t size); /* gs_core.c */
    Port_DrawTouch(Port_Addr(p), (uint32_t)n);
}

/*
 * The PC build wraps Progress_Main (headless.c) to tell the renderer that the menus are running: their 2D is a
 * 4:3 page that the widescreen layout rearranges, not a fight's HUD. headless.c is not part of this build, so
 * the same wrap is registered here (the link adds --wrap=Progress_Main). The character reference's model
 * viewer asks to be treated as a fight between its two calls (menu_h_b.c: Port_MenuScene3D).
 */
int gPortMenuMode;
static int sMenuScene3D;
void Port_MenuScene3D(int on) {
    on = on != 0;
    if (on != sMenuScene3D) {
        sMenuScene3D = on;
        gPortMenuMode = !on;
    }
}
extern int __real_Progress_Main(int arg);
int __wrap_Progress_Main(int arg) {
    extern int Port_Setting(const char *name, int def);
    extern void Demo_SetupBattle(void);
    int r;

    /* test_demo=1 (testing): the attract-demo battle instead of the menus, CPU against CPU, set up exactly as
       headless.c does for BT3_DEMO; the game ends when it comes back to the menus. */
    if (Port_Setting("test_demo", 0) != 0) {
        extern int Port_TestFight(int done); /* port/src/test_fight.c */
        static int sRan;
        if (!Port_TestFight(sRan)) {
            if (sRan > 0) {
                fprintf(stderr, "bt3: battle finished\n");
                exit(0);
            }
            Demo_SetupBattle();
            fprintf(stderr, "bt3: attract-demo battle\n");
        }
        sRan++;
        return 0;
    }
    gPortMenuMode = !sMenuScene3D;
    r = __real_Progress_Main(arg);
    gPortMenuMode = 0;
    return r;
}


/* What gs_core.c asks of the PC's renderer (gs_draw.c) and gs_rsx3d.c does not do. */
int GsGpu_BackendIsGl(void) { return 0; }
void GsGpu_FbUpload(int second) { (void)second; }
void GsGpu_FrameEnd(void) {}
void GsGpu_InterpHurry(int on) { (void)on; }
void GsGpu_InterpPump(int aheadMs, int all) { (void)aheadMs; (void)all; }
void GsGpu_InterpRun(void) {}
void GsGpu_ListStart(void) {}
void GsGpu_Native(int effect) { (void)effect; }
void GsGpu_PagesMoved(uint32_t delta) { (void)delta; }
int GsGpu_ReadFrame(uint32_t fbp, uint8_t *rgba) { (void)fbp; (void)rgba; return 0; }

/* ---- frame skipping (frame_skip) ----------------------------------------------------------------------------
 * The decision lives in gs_draw.c on the PC, which this build does not compile (it is also the SDL/window half).
 * The mechanism is shared (gs_internal.h: GS_NO_PICTURE leaves a tick's drawing and showing out); here is the
 * decision once a tick. plat_stub.c holds the game to the display's blank grid even without a window, and says
 * how far behind that grid the game is as a picture ends: more than a blank behind, the next picture is left
 * out. At most four in a row, so something is shown at least every fifth tick. The "frame_skip" setting turns it
 * off (the PC's "Skip frames instead of slowing down"); on by default as there. */
int gsSkipFrame;
unsigned gPortSkipped; /* pictures left out since the start */
static int sSkipOn = -1, sSkipRun;

int GsDraw_FrameSkip(void) {
    if (sSkipOn < 0) {
        extern int Port_Setting(const char *name, int def);
        sSkipOn = Port_Setting("frame_skip", 1) != 0;
    }
    return sSkipOn;
}

void GsDraw_FrameSkipSet(int on) {
    extern void Port_SettingSave(const char *name, int value);
    sSkipOn = on != 0;
    Port_SettingSave("frame_skip", sSkipOn);
}

void GsDraw_FrameSkipTick(int blanks) { /* those the coming step lasts, which are still to be waited for */
    extern int Port_PaceBehindUs(void);
    extern unsigned long long Port_BlankNs(void);
    extern int Port_Setting(const char *name, int def);
    static int test = -1; /* test_skip=N: N pictures left out for each one drawn, however fast the machine is */
    int behind = Port_PaceBehindUs();
    int skip = GsDraw_FrameSkip() && behind > blanks * (int)(Port_BlankNs() / 1000ull) && sSkipRun < 4;

    if (test < 0) {
        test = Port_Setting("test_skip", 0);
    }
    if (test > 0) {
        skip = sSkipRun < test;
    }

    sSkipRun = skip ? sSkipRun + 1 : 0;
    gsSkipFrame = skip;
    gPortSkipped += (unsigned)skip;
}
