/*
 * Where the game is and where it may write, decided once as it starts.
 *   Installed (a PKG, RPCS3):       both are its USRDIR on the hard disk.
 *   A game folder on a USB drive:   webMAN MOD shows it as the disc, /dev_bdvd, read only. What the port writes goes
 *                                   to a folder of its own, BT3_REGISTRO, on a USB drive or else on the hard disk.
 * Without a place to write the game runs all the same: Port_WritePath gives "", which no call opens.
 * The console test's log (ps3diag.c) goes to the USB drive in both cases, so that it can be taken to a PC.
 */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "ps3_config.h"

#define INSTALLED "/dev_hdd0/game/" PS3_TITLE_ID "/USRDIR"
#define OWN_FOLDER "BT3_REGISTRO"

static char sGame[256], sWrite[64], sLog[256];
static int sLogKnown;

static const char *join(const char *folder, const char *name) {
    static char ring[8][320];
    static unsigned next;
    char *path = ring[__sync_fetch_and_add(&next, 1) % 8];

    snprintf(path, sizeof(ring[0]), "%s%s%s", folder, folder[0] != '\0' ? "/" : "", folder[0] != '\0' ? name : "");
    return path;
}

/* The data manifest beside EBOOT.BIN: without it the program is of no use, so it marks the game's folder. */
static int is_game(const char *folder) {
    struct stat st;
    return stat(join(folder, "EBOOT.BIN.dat"), &st) == 0;
}

/* Makes the port's own folder on a drive and writes a byte there: the drive may be full or write-protected. */
static int own_folder(const char *drive, char *out, size_t size) {
    struct stat st;
    const char *probe;
    int fd, ok;

    if (stat(drive, &st) != 0) {
        return 0;
    }
    snprintf(out, size, "%s/" OWN_FOLDER, drive);
    mkdir(out, 0777);
    probe = join(out, "prueba.tmp");
    fd = open(probe, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    ok = fd >= 0 && write(fd, "1", 1) == 1;
    if (fd >= 0) {
        close(fd);
        unlink(probe);
    }
    if (!ok) {
        out[0] = '\0';
    }
    return ok;
}

static int usb_folder(char *out, size_t size) {
    char drive[16];
    int i;

    for (i = 0; i < 8; i++) {
        snprintf(drive, sizeof(drive), "/dev_usb%03d", i);
        if (own_folder(drive, out, size)) {
            return 1;
        }
    }
    return 0;
}

void Port_PathsInit(const char *program) {
    static const char *const known[] = {"/dev_bdvd/PS3_GAME/USRDIR", "/app_home/PS3_GAME/USRDIR", INSTALLED};
    const char *slash = program != NULL ? strrchr(program, '/') : NULL;
    unsigned i;

    if (slash != NULL && (size_t)(slash - program) < sizeof(sGame)) {
        snprintf(sGame, sizeof(sGame), "%.*s", (int)(slash - program), program);
    }
    for (i = 0; i < sizeof(known) / sizeof(known[0]) && (sGame[0] == '\0' || !is_game(sGame)); i++) {
        snprintf(sGame, sizeof(sGame), "%s", known[i]);
    }
    if (Port_Installed()) {
        snprintf(sWrite, sizeof(sWrite), "%s", sGame);
    } else if (!usb_folder(sWrite, sizeof(sWrite))) {
        own_folder("/dev_hdd0", sWrite, sizeof(sWrite));
    }
}

int Port_Installed(void) { return strncmp(sGame, "/dev_hdd0/", 10) == 0; }
const char *Port_GamePath(const char *name) { return join(sGame, name); }
const char *Port_WritePath(const char *name) { return join(sWrite, name); }

const char *Port_LogPath(const char *name) {
    if (!sLogKnown) {
        sLogKnown = 1;
        if (!Port_Installed() || !usb_folder(sLog, sizeof(sLog))) {
            snprintf(sLog, sizeof(sLog), "%s", sWrite);
        }
    }
    return join(sLog, name);
}
