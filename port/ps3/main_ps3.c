/*
 * PS3 start-up (the crt starts stdio before it calls here; see hello/ for the custom link script):
 *  - choose the game's data root and put it in BT3_DATA (the port reads getenv("BT3_DATA") in many
 *    places: plat_file.c, plat_mem.c, menu_text.c, ...), then check that the gamedata is there;
 *  - hand control to the game: Port_GameEnter moves onto the game's own 16 MB stack at 0x02000000
 *    (lv2_bt3.x placed the whole memory map) and runs game_main → main().
 *
 * The pads and the clock start lazily (ps3pad.c, ps3time.c). Gamedata lives under
 * /dev_hdd0/game/BT3P00001/USRDIR/gamedata; saves will use the title's native SaveData area.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/process.h>
#include "ps3_config.h"
#include "ps3video.h"
#include "gs/gs_2d.h"

/* Standard PSL1GHT process metadata; BT3 switches to its own 16 MB game stack later. */
SYS_PROCESS_PARAM(1001, 0x100000);

extern int Port_GameEnter(int argc, char **argv);
extern void Port_BootLog(const char *msg);
extern void Port_Ps3InitMemory(void);
extern void Gs_MenuBlendSelfTest(void); /* temporary: the vector blend against the scalar reference */
extern int gsBlendMode; /* gs_core.c: test_blend, 0 auto / 1 scalar / 2 vector */
extern int Port_Setting(const char *name, int def); /* plat_settings.c */

/* The game's files are compiled with glibc's headers, where stderr is a variable; newlib has only a macro. */
FILE *gGameStderr __asm__("stderr");

static int file_readable(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return 0;
    }
    fclose(f);
    return 1;
}

int __wrap_main(int argc, char **argv) { /* the link runs crt's call to main through here (--wrap=main) */
    const char *root = getenv("BT3_DATA");
    char probe[512];
    char line[640];

    /* A retail console has no terminal. test_stderr_log=1 keeps what the game prints to stderr (the
       frame-time and PROF lines, the stage traces) in USRDIR/bt3log.txt so a bench run can be read
       afterwards. Off by default: every line is a synchronous HDD write, which used to cost frames.
       Port_Setting only reads the small text file, so it is safe this early. */
    /* A retail console has no terminal. test_stderr_log=1 keeps what the game prints to stderr (the
       frame-time and PROF lines, the stage traces) in USRDIR/bt3log.txt so a bench run can be read
       afterwards. Off by default: every line is a synchronous HDD write, which used to cost frames.
       Port_Setting only reads the small text file, so it is safe this early. */
    if (Port_Setting("test_stderr_log", 0) != 0 &&
        freopen("/dev_hdd0/game/BT3P00001/USRDIR/bt3log.txt", "w", stderr) != NULL) {
        setvbuf(stderr, NULL, _IONBF, 0);
    }
    gGameStderr = stderr;
    Port_BootLog("main: enter");
    if (root == NULL || root[0] == '\0') {
        root = PS3_DATA_ROOT;
    }
    snprintf(line, sizeof(line), "main: root=%s", root);
    Port_BootLog(line);
    fprintf(stderr, "bt3-ps3: data root is %s\n", root);
    /* The original disc tree: the AFS archives are read in place (plat_file.c). The PC setup's <root>/disc
       layout is accepted too, for a folder copied from the PC. */
    snprintf(probe, sizeof(probe), "%s/DATA/PZS3US1.AFS", root);
    if (!file_readable(probe)) {
        snprintf(probe, sizeof(probe), "%s/disc/DATA/PZS3US1.AFS", root);
    }
    if (!file_readable(probe)) {
        snprintf(probe, sizeof(probe), "%s/DATA/PZS3US1.afs", root);
    }
    if (!file_readable(probe)) {
        snprintf(line, sizeof(line), "main: data missing (%s)", probe);
        Port_BootLog(line);
        fprintf(stderr, "bt3-ps3: the game's data is not in place: %s/DATA/PZS3US1.AFS is missing\n"
                        "bt3-ps3: copy the disc's DATA folder (PZS3US0/1/2.AFS and the streams) to %s\n",
                root, root);
        return 2;
    }
    if (setenv("BT3_DATA", root, 1) != 0 || setenv("BT3_DISC", root, 1) != 0) {
        Port_BootLog("main: cannot set BT3_DATA/BT3_DISC");
        fprintf(stderr, "bt3-ps3: cannot set BT3_DATA\n");
        return 2;
    }
    Port_BootLog("main: data ok");
    Port_Ps3InitMemory(); /* the crt does not run .init_array constructors; this loads the game's data tables */
    Port_BootLog("main: game tables loaded");
    /* test_blend: 0 auto (vector only on 16-byte-aligned destinations), 1 scalar, 2 force vector.
       The setting is diagnostic; the default is the correct path. */
    gsBlendMode = Port_Setting("test_blend", 0);
    if (gsBlendMode < 0 || gsBlendMode > 2) {
        gsBlendMode = 0;
    }
    Gs_MenuBlendSelfTest();
    fprintf(stderr, "bt3-ps3: game data is in place, starting RSX video\n");
    if (Port_Ps3VideoInit() != 0) {
        Port_BootLog("main: video init failed");
        return 2;
    }
    Port_BootLog("main: video ready");
    Gs_Rsx2dInit(); /* test_rsx2d: install the accelerated 2D backend for bring-up */
    GsGpu_Init();   /* rsx3d=0: the software draws the fights too */
    fprintf(stderr, "bt3-ps3: video is ready, starting the game\n");
    Port_BootLog("main: entering game");
    {
        int result = Port_GameEnter(argc, argv);
        snprintf(line, sizeof(line), "main: game returned %d", result);
        Port_BootLog(line);
        return result;
    }
}
