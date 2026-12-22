/*
 * The host's open files behind the game's file handles (plat_file.c).
 *
 * A handle the game holds says only which file it is and where its read position is: things that can be saved and
 * restored with the game's state. The operating system's file objects are kept here, outside that state, found by
 * the file's relative path and opened when first needed; a read always says where in the file it reads. So a frame
 * that is run again after a restore (online play rewinds and replays frames) opens and reads the same files and
 * gets the same data, and nothing is opened or closed twice. A few dozen files stay open; the one unused longest
 * is closed when another is needed.
 *
 * On a PS3 install the game's files are entries of the original AFS archives (DATA/PZS3USn.AFS), read in place:
 * each entry is a byte range of an archive, and the archives themselves stay open here (three of them), so the
 * game needs no unpacked copy. The ranges are what Port_AfsLookup (plat_file.c) reads from the archive's table.
 * (Its variables must NOT be part of the saved state: port/tools/make_state.py leaves this file out.)
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#if defined(PORT_PS3)
#include <unistd.h>
#endif
extern void Port_StateTouch(void *p, unsigned long n); /* gs/state.c */

extern const char *Port_FileRoot(void);              /* plat_file.c: BT3_DATA or "gamedata" */
extern const char *Port_DiscRoot(void);              /* plat_file.c: the disc tree (the archives' parent) */
extern int Port_AfsLookup(const char *rel, char *path, size_t n, long *base, long *size); /* plat_file.c */
extern int Port_IsAfsEntry(const char *rel); /* plat_file.c: pzs3usN/xxxxx.bin */

enum { SLOTS = 32, AFSS = 4 };
static struct {
    char rel[128];
    FILE *fp;
    long base; /* first byte of the file in `fp` (0 unless it is an archive entry) */
    long size;
    unsigned long used;
    int shared; /* `fp` is one of the archives below: not closed with the slot */
} sSlot[SLOTS];
static struct { FILE *fp; char path[600]; } sAfs[AFSS];
static unsigned long sClock;
static volatile int sLock;

/* An archive opened once and kept: all reads seek first, and they are serialized by sLock. */
static FILE *afs_handle(const char *path) {
    int i, free_slot = -1;

    for (i = 0; i < AFSS; i++) {
        if (sAfs[i].fp != NULL && strcmp(sAfs[i].path, path) == 0) {
            return sAfs[i].fp;
        }
        if (sAfs[i].fp == NULL && free_slot < 0) {
            free_slot = i;
        }
    }
    if (free_slot < 0) {
        return NULL;
    }
    if ((sAfs[free_slot].fp = fopen(path, "rb")) == NULL) {
        return NULL;
    }
    snprintf(sAfs[free_slot].path, sizeof(sAfs[free_slot].path), "%s", path);
    return sAfs[free_slot].fp;
}

/* Opens the host file the game gets for `rel` (its path under the data root) and says which it is: a stage or a
   song added from outside the disc (the stage / song list names the file), else the file under mods/, else the
   original, else the entry of the original archive. NULL if there is none; `path` then holds the last place
   looked at. `base`/`size` describe the entry inside `fp`; `shared` says the handle belongs to the archive table
   (a caller must not close it). This is the ONE place that decides which file is loaded: the gameplay fingerprint
   (plat_fprint.c) hashes what this opens. */
static FILE *open_host(const char *rel, char *path, size_t n, long *base, long *size, int *shared) {
    extern int PortStages_Alias(const char *rel, char *out, unsigned n); /* plat_stages.c */
    extern int PortSongs_Alias(const char *rel, char *out, unsigned n);  /* plat_songs.c: the same for a song */
    char target[256], apath[600];
    FILE *fp = NULL;
    long b = 0, sz = 0;
    int is_afs = 0;

    *base = 0;
    *size = -1;
    if (shared != NULL) {
        *shared = 0;
    }

    /* a stage added from outside the disc: the game asks for a file id past the disc's own, and the file is
       the one the stage list names (plat_stages.c), under the data folder */
    if (PortStages_Alias(rel, target, (unsigned)sizeof(target)) || PortSongs_Alias(rel, target, (unsigned)sizeof(target))) {
        snprintf(path, n, "%s", target); /* as it is (the stages / songs folder), or in the data */
        fp = fopen(path, "rb");
        if (fp == NULL) {
            snprintf(path, n, "%s/%s", Port_FileRoot(), target);
            fp = fopen(path, "rb");
        }
        if (fp != NULL) {
            if (fseek(fp, 0, SEEK_END) == 0) {
                *size = ftell(fp);
            }
            rewind(fp);
        }
    }
#if !defined(PORT_PS3)
    if (fp == NULL) { /* a file under mods/ wins over the original */
        snprintf(path, n, "%s/mods/%s", Port_FileRoot(), rel);
        fp = fopen(path, "rb");
    }
#endif
#if defined(PORT_PS3)
    /* A console install is the original disc tree: a loose file lives in <disc>/DATA and an archive entry is read
       in place from its AFS. The PC setup's loose form (<root>/pzs3usN/xxxxx.bin, <root>/disc/DATA when the disc
       tree is <root>) is not part of it; probing those names only showed up as missing .bin reads in the logs. */
    if (fp == NULL && strncmp(rel, "disc/DATA/", 10) == 0) {
        snprintf(path, n, "%s/DATA/%s", Port_DiscRoot(), rel + 10);
        fp = fopen(path, "rb");
    }
    if (fp == NULL && !Port_IsAfsEntry(rel)) {
        snprintf(path, n, "%s/%s", Port_FileRoot(), rel);
        fp = fopen(path, "rb");
    }
#else
    if (fp == NULL) {
        snprintf(path, n, "%s/%s", Port_FileRoot(), rel);
        fp = fopen(path, "rb");
    }
    if (fp == NULL && strncmp(rel, "disc/DATA/", 10) == 0) {
        /* the loose disc files, in the disc tree itself (a PS3 install: <root>/DATA, not <root>/disc/DATA) */
        snprintf(path, n, "%s/DATA/%s", Port_DiscRoot(), rel + 10);
        fp = fopen(path, "rb");
    }
#endif
    if (fp == NULL && Port_AfsLookup(rel, apath, sizeof(apath), &b, &sz)) {
        snprintf(path, n, "%s", apath);
        if (shared != NULL) {
            fp = afs_handle(apath);
            if (fp != NULL) {
                *shared = 1;
            }
        } else {
            fp = fopen(apath, "rb");
            if (fp != NULL && fseek(fp, b, SEEK_SET) != 0) {
                fclose(fp);
                fp = NULL;
            }
        }
        is_afs = fp != NULL;
    }
    if (fp == NULL) {
        return NULL;
    }
    if (!is_afs && *size < 0) {
        if (fseek(fp, 0, SEEK_END) == 0) {
            *size = ftell(fp);
        }
        rewind(fp);
    }
    *base = b;
    if (is_afs) {
        *size = sz;
    }
    return fp;
}

/* The same without the entry's place in the file (for callers that read it from the start, as the game does). */
FILE *Port_FileOpenHost(const char *rel, char *path, size_t n) {
    long base, size;
    return open_host(rel, path, n, &base, &size, NULL);
}

static int slot_of(const char *rel) {
    char path[600];
    long base = 0, size = -1;
    int i, old = 0, shared = 0;
    FILE *fp;

    for (i = 0; i < SLOTS; i++) {
        if (sSlot[i].fp != NULL && strcmp(sSlot[i].rel, rel) == 0) {
            sSlot[i].used = ++sClock;
            return i;
        }
    }
    fp = open_host(rel, path, sizeof(path), &base, &size, &shared);
    if (fp == NULL) {
#if defined(PORT_PS3)
        {
            /* On the console there is no stderr to read afterwards: leave the miss in the stage trace (bootlog and
               bt3trace.txt with trace_file=1), so a file the game then retries forever can be identified. */
            char line[700];
            extern void Port_StageTrace(const char *what);
            snprintf(line, sizeof(line), "file not found: %s (as %s)", path, rel);
            Port_StageTrace(line);
        }
#else
        fprintf(stderr, "bt3: file not found: %s\n", path);
#endif
        return -1;
    }
    for (i = 0; i < SLOTS; i++) {
        if (sSlot[i].fp == NULL) {
            old = i;
            break;
        }
        if (sSlot[i].used < sSlot[old].used) {
            old = i;
        }
    }
    if (sSlot[old].fp != NULL && !sSlot[old].shared) {
        fclose(sSlot[old].fp);
    }
    snprintf(sSlot[old].rel, sizeof(sSlot[old].rel), "%s", rel);
    sSlot[old].fp = fp;
    sSlot[old].base = base;
    sSlot[old].size = size;
    sSlot[old].shared = shared;
    {
        extern int Port_StageFits(const char *rel, long size); /* plat_stages.c */
        extern int Port_StageBufSize(void);
        if (!Port_StageFits(rel, size)) {
            fprintf(stderr, "bt3: the stage file %s is %ld bytes; the game has room for %d. It cannot be loaded.\n", path, size,
                    Port_StageBufSize());
            exit(2);
        }
    }
    sSlot[old].used = ++sClock;
    return old;
}

/* The file's size in bytes, or -1 if there is no such file. */
long Port_FileSize(const char *rel) {
    long size;
    int i;
    while (__sync_lock_test_and_set(&sLock, 1)) {
    }
    i = slot_of(rel);
    size = i < 0 ? -1 : sSlot[i].size;
    __sync_lock_release(&sLock);
    return size;
}

/* Reads `bytes` bytes at `offset`; returns how many there were. */
size_t Port_FileReadAt(const char *rel, long offset, void *buf, size_t bytes) {
    size_t got = 0;
    int i;
    while (__sync_lock_test_and_set(&sLock, 1)) {
    }
    i = slot_of(rel);
#if defined(PORT_PS3)
    if (i >= 0) {
        extern const char *volatile gPortLastFile; /* ps3diag.c */
        gPortLastFile = sSlot[i].rel;
    }
#endif
    if (i >= 0 && offset >= 0 && offset < sSlot[i].size && fseek(sSlot[i].fp, sSlot[i].base + offset, SEEK_SET) == 0) {
        size_t left = (size_t)(sSlot[i].size - offset);
        Port_StateTouch(buf, bytes); /* (gs/state.c: file data straight into watched memory) */
#if defined(PORT_PS3)
        {   /* not through the FILE's small buffer: 1 KB a read is slow from a USB drive */
            ssize_t n;
            int fd = fileno(sSlot[i].fp);
            left = bytes < left ? bytes : left;
            if (lseek(fd, sSlot[i].base + offset, SEEK_SET) >= 0) {
                while (got < left && (n = read(fd, (char *)buf + got, left - got)) > 0) {
                    got += (size_t)n;
                }
            }
        }
#else
        got = fread(buf, 1, bytes < left ? bytes : left, sSlot[i].fp);
#endif
    }
    __sync_lock_release(&sLock);
    return got;
}
