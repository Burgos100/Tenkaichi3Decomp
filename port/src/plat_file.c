/*
 * The game's file access on PC and PS3.
 *
 * The game reads everything through CRI's ADXF library: three AFS archives ("partitions" 0..2), files addressed by
 * (partition, index), read in 2048-byte sectors, asynchronously. The data root holds the disc's files in either of
 * two layouts:
 *   - the original disc tree as it is (a PS3 install): <root>/DATA/PZS3US1.AFS and the loose files beside it;
 *   - the PC setup's unpacked form: <root>/disc/DATA/... for the loose files, and one file per archive entry in
 *     <root>/pzs3us1/00042.bin (partition 1, index 42).
 * The PC build tries both. The PS3 build reads the original disc tree: an archive entry is always the byte range
 * of its AFS, never a loose pzs3usN/xxxxx.bin copy (Port_IsAfsEntry rules those out of the host-path probes).
 * A file under <root>/mods/<same relative path> is used instead of the original: that is the whole modding
 * mechanism for now. BT3_DISC names the disc tree when it is not <root> or <root>/disc (the PS3 start-up does).
 */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "plat_stages.h"
#include "plat_songs.h"
#if defined(PORT_PS3)
#include <fcntl.h>
#include <unistd.h>
#include "ps3_config.h"
#include "../ps3/ps3audio.h"
#endif

#define SECTOR 2048
enum { STAT_STOP = 1, STAT_READING = 2, STAT_READEND = 3, STAT_ERROR = 4 };

/* What the game holds for an open file. Only what can be saved and restored with the game's state: which file, its
   size, the read position, the status. The host's own file objects are in plat_fcache.c. */
typedef struct PortFile {
    char rel[128];
    int32_t sizeSct;
    int32_t posSct;
    int32_t stat;
#if defined(PORT_PS3)
    int32_t nsct;   /* STAT_READING: the sectors asked for, */
    PortLoad *load; /* and what reads them */
#endif
} PortFile;

extern long Port_FileSize(const char *rel); /* plat_fcache.c */
extern void Port_TestSlow(int what, int amount); /* gs/net.c: testing, a machine that is slow at this */
extern size_t Port_FileReadAt(const char *rel, long offset, void *buf, size_t bytes);

static char sPartDir[8][64];
char gPortMoviePath[512]; /* host path of the movie file opened last */
int Port_FilePath(int ptid, int flid, const char *fname, char *out, int size);
extern void *Port_LowAlloc(size_t size); /* plat_mem.c */
extern void Port_LowFree(void *addr);

static const char *root(void) {
    const char *r = getenv("BT3_DATA");
#if defined(PORT_PS3)
    /* The console start-up sets BT3_DATA, but a constructor that runs before it (Port_MapMemory) would otherwise
       cache "gamedata" and the game would fail to find its data. The installed tree is always at this path. */
    if (r == NULL || r[0] == '\0') {
        r = PS3_DATA_ROOT;
    }
#endif
    return r != NULL ? r : "gamedata";
}
const char *Port_FileRoot(void) { return root(); }

/* The disc tree: BT3_DISC when the start-up set it, else <root>/disc for the PC setup's layout, else <root> for an
   untouched disc tree. Cached: the environment does not change after the start-up. */
const char *Port_DiscRoot(void) {
    static char sRoot[512];
    static int sInit;

    if (!sInit) {
        const char *d = getenv("BT3_DISC");
        struct stat st;
        char probe[600];

        if (d != NULL && d[0] != '\0') {
            snprintf(sRoot, sizeof(sRoot), "%s", d);
        } else {
            snprintf(probe, sizeof(probe), "%s/disc", root());
            if (stat(probe, &st) == 0 && S_ISDIR(st.st_mode)) {
                snprintf(sRoot, sizeof(sRoot), "%s/disc", root());
            } else {
                snprintf(sRoot, sizeof(sRoot), "%s", root());
            }
        }
        sInit = 1;
    }
    return sRoot;
}

/* A little-endian word of the disc's data (the PS2's order; the PS3 is big-endian). */
static uint32_t afs_le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* Whether a name the game uses is an entry of an AFS archive ("pzs3usN/xxxxx.bin") rather than a loose file. */
int Port_IsAfsEntry(const char *rel) {
    return rel != NULL && strlen(rel) >= 8 && strncmp(rel, "pzs3", 4) == 0 && rel[6] >= '0' && rel[6] <= '9' && rel[7] == '/';
}

#if defined(PORT_PS3)
/* The archives' tables of contents, 550 KB in all, read once: each took the game's thread an opening and three reads of
   the USB drive, twice for every line spoken in the menus. NULL: no such archive. */
static const uint8_t *afs_table(const char *path, uint32_t *count, uint32_t *end) {
    static struct { char path[256]; uint8_t *table; uint32_t count, end; } sAfs[4];
    uint8_t h[8];
    size_t got = 0;
    ssize_t n;
    off_t size;
    int i, fd;

    for (i = 0; i < 4 && sAfs[i].table != NULL; i++) {
        if (strcmp(sAfs[i].path, path) == 0) {
            *count = sAfs[i].count;
            *end = sAfs[i].end;
            return sAfs[i].table;
        }
    }
    if (i == 4 || strlen(path) >= sizeof(sAfs[i].path) || (fd = open(path, O_RDONLY)) < 0) {
        return NULL;
    }
    if (read(fd, h, 8) == 8 && memcmp(h, "AFS\0", 4) == 0 && (*count = afs_le32(h + 4)) != 0 && *count <= 1000000u &&
        (sAfs[i].table = malloc(*count * 8)) != NULL) {
        while (got < *count * 8 && (n = read(fd, sAfs[i].table + got, *count * 8 - got)) > 0) {
            got += (size_t)n;
        }
        size = lseek(fd, 0, SEEK_END);
        if (got == *count * 8 && size > 0) {
            strcpy(sAfs[i].path, path);
            sAfs[i].count = *count;
            sAfs[i].end = *end = (uint32_t)size;
        } else {
            free(sAfs[i].table);
            sAfs[i].table = NULL;
        }
    }
    close(fd);
    return sAfs[i].table;
}

int Port_AfsLookup(const char *rel, char *path, size_t n, long *base, long *size) {
    const uint8_t *table;
    uint32_t count, end, off, sz;
    int idx;

    if (!Port_IsAfsEntry(rel) || snprintf(path, n, "%s/DATA/PZS3%c%c%c.AFS", Port_DiscRoot(), toupper((unsigned char)rel[4]),
                                         toupper((unsigned char)rel[5]), rel[6]) >= (int)n ||
        (table = afs_table(path, &count, &end)) == NULL) {
        return 0;
    }
    idx = atoi(rel + 8);
    if (idx < 0 || (uint32_t)idx >= count) {
        return 0;
    }
    off = afs_le32(table + idx * 8);
    sz = afs_le32(table + idx * 8 + 4);
    if (off > end || sz > end - off) {
        return 0;
    }
    *base = (long)off;
    *size = (long)sz;
    return 1;
}
#else
/* "pzs3us1/00042.bin" -> where entry 42 lives inside <disc>/DATA/PZS3US1.AFS. Opens the archive, reads its table
   and closes it again; `path` gets the archive's host path. 0 when the name is not an archive entry, or the
   archive or the entry is not there. */
int Port_AfsLookup(const char *rel, char *path, size_t n, long *base, long *size) {
    char upper[16], lower[16];
    uint8_t h[8];
    FILE *fp;
    uint32_t count, off, sz;
    long end;
    int i, idx;

    if (!Port_IsAfsEntry(rel)) {
        return 0;
    }
    for (i = 0; i < 7; i++) {
        upper[i] = (char)toupper((unsigned char)rel[i]);
        lower[i] = (char)tolower((unsigned char)rel[i]);
    }
    upper[7] = lower[7] = '\0';
    if (snprintf(path, n, "%s/DATA/%s.AFS", Port_DiscRoot(), upper) >= (int)n) {
        return 0;
    }
    fp = fopen(path, "rb");
    if (fp == NULL) {
        if (snprintf(path, n, "%s/DATA/%s.AFS", Port_DiscRoot(), lower) >= (int)n) {
            return 0;
        }
        fp = fopen(path, "rb");
        if (fp == NULL) {
            return 0;
        }
    }
    if (fread(h, 1, 8, fp) != 8 || memcmp(h, "AFS\0", 4) != 0) {
        goto fail;
    }
    count = afs_le32(h + 4);
    idx = atoi(rel + 8);
    if (idx < 0 || (uint32_t)idx >= count || count > 1000000u) {
        goto fail;
    }
    if (fseek(fp, 8 + (long)idx * 8, SEEK_SET) != 0 || fread(h, 1, 8, fp) != 8) {
        goto fail;
    }
    off = afs_le32(h);
    sz = afs_le32(h + 4);
    if (fseek(fp, 0, SEEK_END) != 0 || (end = ftell(fp)) < 0 || off > (uint32_t)end || sz > (uint32_t)end - off) {
        goto fail;
    }
    *base = (long)off;
    *size = (long)sz;
    fclose(fp);
    return 1;
fail:
    fclose(fp);
    return 0;
}
#endif

/* The same, with the archive opened and left positioned at the entry; the caller reads from it and closes it. */
int Port_AfsResolve(const char *rel, char *path, size_t n, long *base, long *size, FILE **out) {
    long b, sz;

    if (!Port_AfsLookup(rel, path, n, &b, &sz)) {
        return 0;
    }
    *out = fopen(path, "rb");
    if (*out == NULL || fseek(*out, b, SEEK_SET) != 0) {
        if (*out != NULL) {
            fclose(*out);
        }
        return 0;
    }
    *base = b;
    *size = sz;
    return 1;
}

/* The archive entry name inside a host path ("<root>/pzs3us2/00481.bin"), or NULL. */
static const char *afs_rel_of(const char *path) {
    const char *p, *rel = NULL;

    for (p = path; (p = strstr(p, "pzs3us")) != NULL; p += 6) {
        if (p[6] >= '0' && p[6] <= '9' && p[7] == '/' && (p == path || p[-1] == '/' || p[-1] == '\\')) {
            rel = p;
        }
    }
    return rel;
}

/* Reads a whole file the way the game sees it: a host path (a loose disc file, an added song) or an archive entry
   named "pzs3usN/xxxxx.bin" (also when that name is the tail of a host path). NULL when it cannot be read; the
   bytes are malloc'd and *size is their count. */
uint8_t *Port_FileLoad(const char *path, long *size) {
    char apath[600];
    long base = 0, n;
    const char *rel = afs_rel_of(path);
    uint8_t *buf;
    FILE *fp;

#if defined(PORT_PS3)
    /* An archive entry is not a host path on the console, and the PC setup's loose pzs3usN/xxxxx.bin files are
       not part of a console install: read the entry from the original AFS directly instead of failing a probe. */
    fp = (rel != NULL && rel == path) ? NULL : fopen(path, "rb");
#else
    fp = fopen(path, "rb");
#endif
    if (fp == NULL) {
        if (rel == NULL || !Port_AfsResolve(rel, apath, sizeof(apath), &base, &n, &fp)) {
            return NULL;
        }
    } else {
        if (fseek(fp, 0, SEEK_END) != 0 || (n = ftell(fp)) < 0 || fseek(fp, 0, SEEK_SET) != 0) {
            fclose(fp);
            return NULL;
        }
    }
    buf = malloc((size_t)n + 1);
    if (buf == NULL || (n > 0 && fread(buf, 1, (size_t)n, fp) != (size_t)n)) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    buf[n] = '\0';
    if (size != NULL) {
        *size = n;
    }
    return buf;
}

/* Whether the game's file is there (a host path or an archive entry), without reading it. */
int Port_FileExists(const char *path) {
    char apath[600];
    long base, size;
    const char *rel = afs_rel_of(path);
#if defined(PORT_PS3)
    FILE *fp = (rel != NULL && rel == path) ? NULL : fopen(path, "rb");
#else
    FILE *fp = fopen(path, "rb");
#endif

    if (fp != NULL) {
        fclose(fp);
        return 1;
    }
    return rel != NULL && Port_AfsLookup(rel, apath, sizeof(apath), &base, &size);
}

/* BT3_FILE_ALIAS="rel=target;rel=target": a file the game asks for (its path under the data root) served from
   somewhere else. A missing archive entry (a new id) gets a host file this way. The manifest of added stages
   (port/plat_stages.c) is checked first. */
static const char *alias_target(const char *rel) {
    static char buf[512];
    const char *list = getenv("BT3_FILE_ALIAS");
    const char *p, *eq, *end;
    size_t rl = strlen(rel);

    if (PortStages_Alias(rel, buf, sizeof(buf))) {
        return buf;
    }
    if (PortSongs_Alias(rel, buf, sizeof(buf))) {
        return buf;
    }
    if (list == NULL) {
        return NULL;
    }
    for (p = list; *p != '\0'; p = end + 1) {
        eq = strchr(p, '=');
        end = strchr(p, ';');
        if (eq == NULL || (end != NULL && eq > end)) {
            if (end == NULL) break;
            continue;
        }
        if ((size_t)(eq - p) == rl && strncmp(p, rel, rl) == 0) {
            size_t n = end != NULL ? (size_t)(end - (eq + 1)) : strlen(eq + 1);
            if (n >= sizeof(buf)) n = sizeof(buf) - 1;
            memcpy(buf, eq + 1, n);
            buf[n] = '\0';
            return buf;
        }
        if (end == NULL) break;
    }
    return NULL;
}

static PortFile *open_rel(const char *rel) {
    PortFile *f;
    long size = Port_FileSize(rel); /* (says so itself when the file is missing) */

    if (size < 0) {
        return NULL;
    }
    f = Port_LowAlloc(sizeof(PortFile)); /* the game keeps the handle in a 4-byte pointer */
    snprintf(f->rel, sizeof(f->rel), "%s", rel);
    f->sizeSct = (int32_t)((size + SECTOR - 1) / SECTOR);
    f->stat = STAT_STOP;
    return f;
}

/* The host path of a game file, for code that reads files itself (the sound streams): file `flid` of partition
   `ptid`, or with `fname` a loose file of the disc's data directory. A file under mods/ wins. 0 = not found. */
int Port_FilePath(int ptid, int flid, const char *fname, char *out, int size) {
    char rel[256];
    FILE *fp = NULL;
    int n;

    if (out != NULL && size > 0) {
        out[0] = '\0'; /* a miss leaves no path behind (callers may look at it even then) */
    }
    if (fname != NULL) {
        n = snprintf(rel, sizeof(rel), "disc/DATA/");
        for (; *fname != '\0' && *fname != ';' && n < 255; fname++) {
            rel[n++] = *fname == '\\' ? '/' : (char)toupper((unsigned char)*fname);
        }
        rel[n] = '\0';
    } else {
        snprintf(rel, sizeof(rel), "%s/%05d.bin", sPartDir[ptid & 7], flid);
    }
    {
        /* The streamed audio (a song added from outside the disc) reads through this path, so the manifest's
           aliases must apply here too, not only in open_rel. The alias is only a first place to look; when its
           file is not there the original name is still tried below (as open_host does). */
        const char *a = alias_target(rel);
        if (a != NULL) {
            char alt[600];
            fp = fopen(a, "rb"); /* as it is (the songs folder next to the game) */
            if (fp != NULL) {
                fclose(fp);
                snprintf(out, (size_t)size, "%s", a);
                return 1;
            }
            snprintf(alt, sizeof(alt), "%s/%s", root(), a);
            fp = fopen(alt, "rb");
            if (fp != NULL) {
                fclose(fp);
                snprintf(out, (size_t)size, "%s", alt);
                return 1;
            }
        }
    }
#if !defined(PORT_PS3)
    snprintf(out, (size_t)size, "%s/mods/%s", root(), rel);
    fp = fopen(out, "rb");
#endif
    if (fp == NULL) {
        if (fname != NULL) {
            /* the loose disc files: <disc>/DATA, in either layout */
            snprintf(out, (size_t)size, "%s/DATA/%s", Port_DiscRoot(), rel + 10);
            fp = fopen(out, "rb");
        } else {
#if !defined(PORT_PS3)
            /* The PC setup keeps one file per archive entry (pzs3usN/xxxxx.bin). A console install does not:
               those entries are read in place from the AFS below, so do not probe for the old files there. */
            snprintf(out, (size_t)size, "%s/%s", root(), rel);
            fp = fopen(out, "rb");
#endif
        }
    }
    if (fp == NULL && fname == NULL) {
        /* The original archives read in place (a PS3 install): the entry has no host path of its own, so its
           name relative to the data root is the handle (Port_FileLoad, plat_file.c, opens it). */
        char apath[600];
        long base, entrySize;
        if (Port_AfsLookup(rel, apath, sizeof(apath), &base, &entrySize)) {
            snprintf(out, (size_t)size, "%s", rel);
            return 1;
        }
        return 0;
    }
    if (fp == NULL) {
        return 0;
    }
    fclose(fp);
    return 1;
}

/* "pzs3us1.afs" (any case, any directory, optional ";1") -> folder "pzs3us1". */
int ADXF_LoadPartitionNw(int ptid, char *fname, void *dir, void *ptinfo) {
    const char *base = fname;
    const char *p;
    int n = 0;

    (void)dir;
    (void)ptinfo;
    for (p = fname; *p != '\0'; p++) {
        if (*p == '/' || *p == '\\') {
            base = p + 1;
        }
    }
    for (p = base; *p != '\0' && *p != '.' && n < 63; p++) {
        sPartDir[ptid & 7][n++] = (char)tolower((unsigned char)*p);
    }
    sPartDir[ptid & 7][n] = '\0';
    return 0;
}

int ADXF_GetPtStat(int ptid) {
#if defined(PORT_PS3)
    return STAT_READEND;
#else
    return sPartDir[ptid & 7][0] != '\0' ? STAT_READEND : STAT_STOP;
#endif
}

void *ADXF_OpenAfs(int ptid, int flid) {
    char rel[128];

    snprintf(rel, sizeof(rel), "%s/%05d.bin", sPartDir[ptid & 7], flid);
    return open_rel(rel);
}

/* A file outside the archives, named relative to the disc's data directory. */
void *ADXF_Open(char *fname, void *atr) {
    char rel[256];
    int n;

    (void)atr;
    n = snprintf(rel, sizeof(rel), "disc/DATA/");
    for (; *fname != '\0' && *fname != ';' && n < 255; fname++) {
        rel[n++] = *fname == '\\' ? '/' : (char)toupper((unsigned char)*fname);
    }
    rel[n] = '\0';
    if (n > 4 && strcmp(&rel[n - 4], ".PSS") == 0) { /* a movie: its decoder (plat_movie.c) needs the path */
        Port_FilePath(0, 0, &rel[10], gPortMoviePath, sizeof(gPortMoviePath));
    }
    return open_rel(rel);
}

#if defined(PORT_PS3)
/* The archives are read behind the game's back (ps3audio.c), as the PS2's drive did: the game starts a read, goes on
   and asks for its state. Takes over a read that is through. */
static void read_poll(PortFile *f) {
    if (f->load != NULL && Port_LoadDone(f->load)) {
        Port_LoadDrop(f->load);
        f->load = NULL;
        f->posSct += f->nsct;
        f->stat = STAT_READEND;
    }
}

/* 0: not an entry of an archive (the movies), or the thread cannot take it. */
static int read_start(PortFile *f, int nsct, void *buf) {
    extern const char *volatile gPortLastFile; /* ps3diag.c */
    extern void Port_StateTouch(void *p, unsigned long n); /* ps3compat.c */
    static char name[128];
    char path[600];
    long base, size, at = (long)f->posSct * SECTOR, bytes = (long)nsct * SECTOR;

    if (bytes <= 0 || !Port_AfsLookup(f->rel, path, sizeof(path), &base, &size)) {
        return 0;
    }
    bytes = bytes < size - at ? bytes : size - at;
    Port_StateTouch(buf, (unsigned long)nsct * SECTOR); /* (the list being drawn may have what is there) */
    f->load = Port_LoadInto(path, (uint32_t)(base + at), (uint32_t)bytes, buf);
    if (f->load == NULL) {
        return 0;
    }
    snprintf(name, sizeof(name), "%s", f->rel);
    gPortLastFile = name;
    memset((uint8_t *)buf + bytes, 0, (size_t)nsct * SECTOR - (size_t)bytes);
    f->nsct = nsct;
    f->stat = STAT_READING;
    if (getenv("BT3_SOUND_TICKS") != NULL) { /* a run that has to be the same every time: read at once */
        while (!Port_LoadDone(f->load)) {
            Port_LoadNap();
        }
    }
    return 1;
}
#endif

void ADXF_Close(void *h) {
    PortFile *f = h;

    if (f != NULL) {
#if defined(PORT_PS3)
        Port_LoadDrop(f->load);
#endif
        Port_LowFree(f); /* (the host's file stays open for a while: plat_fcache.c) */
    }
}

int ADXF_GetFsizeSct(void *h) {
    return ((PortFile *)h)->sizeSct;
}

/* Reads nsct sectors at the current position; the part of the last sector behind the end of the file is zero. */
int ADXF_ReadNw(void *h, int nsct, void *buf) {
    PortFile *f = h;
    size_t got;

    Port_TestSlow(0, nsct);
    if (nsct > f->sizeSct - f->posSct) {
        nsct = f->sizeSct - f->posSct;
    }
#if defined(PORT_PS3)
    if (read_start(f, nsct, buf)) {
        return nsct;
    }
#endif
    got = Port_FileReadAt(f->rel, (long)f->posSct * SECTOR, buf, (size_t)nsct * SECTOR);
    memset((uint8_t *)buf + got, 0, (size_t)nsct * SECTOR - got);
    f->posSct += nsct;
    f->stat = STAT_READEND;
    return nsct;
}

int ADXF_Stop(void *h) {
#if defined(PORT_PS3)
    Port_LoadDrop(((PortFile *)h)->load);
    ((PortFile *)h)->load = NULL;
#endif
    ((PortFile *)h)->stat = STAT_STOP;
    return 0;
}

int ADXF_GetStat(void *h) {
#if defined(PORT_PS3)
    read_poll(h);
#endif
    return ((PortFile *)h)->stat;
}

int ADXF_Tell(void *h) {
#if defined(PORT_PS3)
    read_poll(h);
#endif
    return ((PortFile *)h)->posSct;
}

/* CRI set-up and servicing: nothing to do without a drive or a second thread. */
#if defined(PORT_PS3)
void ADXPS2_ExecVint(int mode) {
    extern void Port_AdxService(void); /* gs/snd_adx.c */
    (void)mode;
    Port_AdxService();
}
void ADXM_ExecMain(void) { Port_LoadNap(); }
#else
void ADXPS2_ExecVint(int mode) { (void)mode; }
void ADXM_ExecMain(void) {}
#endif
void ADXPS2_SetupDvdFs(void *param) { (void)param; }
void ADXPS2_LoadFcacheDvd(void *param) { (void)param; }
void ADXPS2_SetupThrd(void *param, int unk) { (void)param; (void)unk; }
/* Waits for the next vertical blank. Headless: the blank happens now (no real-time pacing). */
extern void Port_VBlank(void);
void ADXM_WaitVsync(void) { Port_VBlank(); }
void ADXERR_EntryErrFunc(void (*func)(void *obj, char *msg), void *obj) { (void)func; (void)obj; }

/* The drive: a PS2 DVD is always present and idle (sceCdGetDiskTypeSafe 0x14 = PS2 DVD, sceCdStatus 10 = paused). */
int sceCdGetDiskTypeSafe(void) { return 0x14; }
int sceCdStatus(void) { return 10; }
