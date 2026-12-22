#include "common.h"
#include "sys/file.h"
#include "sys/heap.h"

/* libc */
extern void *memset(void *dst, s32 value, u32 size);

/* Sony libgraph / libcdvd */
extern void *sceGsSyncVCallback(s32 (*handler)(s32));
extern s32 sceCdGetDiskTypeSafe(void);
extern s32 sceCdStatus(void);
extern s32 sceCdSearchFile(void *file, char *name);

/* CRI ADX */
extern void ADXPS2_ExecVint(s32 mode);
extern void ADXPS2_SetupDvdFs(AdxDvdFsParam *param);
extern void ADXPS2_LoadFcacheDvd(AdxFcacheParam *param);
extern void ADXPS2_SetupThrd(void *param, s32 unk);
extern void ADXM_ExecMain(void);
extern void ADXM_WaitVsync(void);
extern void ADXERR_EntryErrFunc(void (*func)(void *obj, char *msg), void *obj);
extern s32 ADXF_LoadPartitionNw(s32 ptid, char *fname, void *dir, void *ptinfo);
extern s32 ADXF_GetPtStat(s32 ptid);
extern ADXF ADXF_Open(char *fname, void *atr);
extern ADXF ADXF_OpenAfs(s32 ptid, s32 flid);
extern void ADXF_Close(ADXF adxf);
extern s32 ADXF_ReadNw(ADXF adxf, s32 nsct, void *buf);
extern s32 ADXF_Stop(ADXF adxf);
extern s32 ADXF_GetFsizeSct(ADXF adxf);
extern s32 ADXF_GetStat(ADXF adxf);
extern void ADXT_Init(void);
extern ADXT_HN ADXT_Create(s32 maxnch, void *work, s32 worksize);
extern void ADXT_SetReloadSct(ADXT_HN adxt, s32 nsct);
extern void ADXT_SetSvrFreq(ADXT_HN adxt, s32 freq);
extern void ADXT_StartAfs(ADXT_HN adxt, s32 patid, s32 fid);

extern u32 gVsyncCount;
extern AfsPartition gAfsPartitionTbl[];
extern AdxPlayer gAdxPlayerTbl[];
extern char *gDiscExeNameTbl[];
extern AdxDvdFsParam gAdxDvdFsParam;
extern AdxFcacheParam gAdxFcacheParam;
extern FileReqQueue gFileReq;
extern char gFileRootDir[];
extern char gFileDirName[];

#if defined(PORT_PS3)
static u32 File_ReadLe32(const u8 *p) {
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

/* A pack starts with [section count][one byte offset per section], the table padded so that section 0
   starts on a 64-byte boundary. A single-texture file (the BPE output of a face or menu picture) starts
   with [texture count][entry table offset in words] instead: count 1, entOfs 8. Swapping that header as
   if it were a pack turns entOfs 8 into 0x08000000 and the relocation reads a bogus entry pointer.
   The alignment word is the reliable discriminator (packs seen: count 1/3/8/9/10/14 -> 64, 28 -> 128,
   40 -> 192; a texture's 8 never matches), and the offsets must stay inside the decoded file. */
void File_ConvertPackHeader(void *pack, s32 size) {
    u8 *p = pack;
    u32 count, table, i, prev;
    if (p == NULL || size < 8) return;
    count = File_ReadLe32(p);
    if (count == 0 || count > 64) return;
    table = (count + 2) * 4; /* the count, the offsets, the end */
    if (table > (u32)size) return;
    if (File_ReadLe32(p + 4) != ((table + 63) & ~63u)) return;
    prev = 0;
    for (i = 1; i <= count + 1; i++) {
        u32 v = File_ReadLe32(p + i * 4);
        if (v < prev || v > (u32)size) return;
        prev = v;
    }
    for (i = 0; i <= count + 1; i++) {
        u32 v = File_ReadLe32(p + i * 4);
        p[i * 4] = (u8)(v >> 24); p[i * 4 + 1] = (u8)(v >> 16);
        p[i * 4 + 2] = (u8)(v >> 8); p[i * 4 + 3] = (u8)v;
    }
}

extern void Port_FileToNative(s32 id, void *file, s32 size); /* port/ps3/le: battle files to host order */

/* A raw menu archive starts with its little-endian section table: the section count, one byte offset
   per section and the end offset. The game reads those words with MPACK_AT, which is a plain u32 load,
   so make them host order once, right after the file was loaded. */
void File_FixPackTable(void *pack) {
    u8 *p = pack;
    u32 count, i;
    if (p == NULL) return;
    count = File_ReadLe32(p);
    if (count > 64) return; /* not a section table */
    for (i = 0; i <= count + 1; i++) {
        u32 v = File_ReadLe32(p + i * 4);
        p[i * 4] = (u8)(v >> 24); p[i * 4 + 1] = (u8)(v >> 16);
        p[i * 4 + 2] = (u8)(v >> 8); p[i * 4 + 3] = (u8)v;
    }
}

/* The tables inside a pack (for example the ModeMenuDescr records of a sub menu's section 6) are little-endian
   like the disc. The game reads them as native s32, so swap the words once after unpacking. */
void File_SwapWordsLe(void *start, void *end) {
    u8 *p = start;
    u8 *e = end;
    if (p == NULL || e == NULL) return;
    while (p + 4 <= e) {
        u8 b0 = p[0], b1 = p[1], b2 = p[2], b3 = p[3];
        p[0] = b3;
        p[1] = b2;
        p[2] = b1;
        p[3] = b0;
        p += 4;
    }
}

/* A pack inside a pack (the item panels of a character select, its chip and stage icon packs): the outer
   table was converted by File_ConvertPackHeader when the section was decoded, but these nested packs are
   stored as they are and are still little-endian. Their size is not known here, so only the shape of the
   table is checked. count may be larger than the 64 of an ordinary pack (the chip pack has 165 sections).
   Idempotent: after the swap the count reads byte-swapped and exceeds maxCount. */
void File_ConvertNestedPack(void *pack, u32 maxCount) {
    u8 *p = pack;
    u32 count, table, i, prev;

    if (p == NULL) return;
    count = File_ReadLe32(p);
    if (count == 0 || count > maxCount) return;
    table = (count + 2) * 4;
    if (File_ReadLe32(p + 4) != ((table + 63) & ~63u)) return;
    prev = 0;
    for (i = 1; i <= count + 1; i++) {
        u32 v = File_ReadLe32(p + i * 4);
        if (v < prev) return;
        prev = v;
    }
    for (i = 0; i <= count + 1; i++) {
        u32 v = File_ReadLe32(p + i * 4);
        p[i * 4] = (u8)(v >> 24);
        p[i * 4 + 1] = (u8)(v >> 16);
        p[i * 4 + 2] = (u8)(v >> 8);
        p[i * 4 + 3] = (u8)v;
    }
}

/* A section that is a plain list (the stage ids, the character cells, the song ids): a little-endian count
   word, three unused words, then count entries of stride bytes. The game reads the count and the entries as
   native s32, so swap them once. The section's end comes from the (already converted) pack table, so a
   damaged count cannot run past the section. Idempotent like File_ConvertNestedPack. */
void File_ConvertListLe(void *pack, u32 section, u32 maxCount, u32 stride) {
    u32 *table = pack;
    u8 *start;
    u8 *end;
    u32 count;

    if (pack == NULL) return;
    start = (u8 *)pack + (table[section] & ~3u);
    end = (u8 *)pack + (table[section + 1] & ~3u);
    if (start + 0x10 > end) return;
    count = File_ReadLe32(start);
    if (count == 0 || count > maxCount) return;
    if (0x10 + count * stride > (u32)(end - start)) return;
    File_SwapWordsLe(start, start + 4);
    File_SwapWordsLe(start + 0x10, start + 0x10 + count * stride);
}

/* A section that is a table of records: swaps its fields once, right after the pack was unpacked. layout gives
   the size of each field of a record ('1', '2' or '4' bytes). */
void File_SwapRecords(void *pack, u32 section, const char *layout) {
    u32 *table = pack;
    u8 *p = (u8 *)pack + (table[section] & ~3u);
    u8 *end = (u8 *)pack + (table[section + 1] & ~3u);
    const char *f = layout;

    while (p + (*f - '0') <= end) {
        u32 width = *f - '0';
        u32 i;
        for (i = 0; i < width / 2; i++) {
            u8 t = p[i];
            p[i] = p[width - 1 - i];
            p[width - 1 - i] = t;
        }
        p += width;
        if (*++f == 0) f = layout;
    }
}
#endif

/* Unused stub that returns 0. */
s32 File_Stub264A50(void) {
    return 0;
}

/* VBlank interrupt handler: counts the frame and runs the CRI vsync work. */
s32 Vsync_Handler(s32 cause) {
    gVsyncCount++;
    ADXPS2_ExecVint(0);
#ifndef PORT
    __asm__ volatile("sync.l\nei");
#endif
    return 0;
}

/* Registers Vsync_Handler as the VBlank callback. */
void Vsync_InstallHandler(void) {
    sceGsSyncVCallback(Vsync_Handler);
}

/* CRI error callback: does nothing (the message printing was stripped). */
void File_AdxErrorCallback(void *obj, char *msg) {
}

/* Starts loading the directory of AFS partition `pt` without blocking. */
s32 File_LoadPartitionNw(s32 pt) {
#if defined(PORT_PS3)
    /* The legacy table contains 32-bit PS2 pointers. Resolve the native folders
       explicitly instead of dereferencing those addresses in the PPU process. */
    static const char *const names[FILE_PT_COUNT] = {
        "pzs3us0.afs", "pzs3us1.afs", "pzs3us2.afs"
    };
    if (pt < 0 || pt >= FILE_PT_COUNT) return -1;
    return ADXF_LoadPartitionNw(pt, (char *)names[pt], NULL, NULL);
#else
    AfsPartition *part = &gAfsPartitionTbl[pt];
    return ADXF_LoadPartitionNw(pt, part->name, NULL, part->info);
#endif
}

/* Returns 1 once the partition directory has been read. */
s32 File_IsPartitionLoaded(s32 pt) {
    return ADXF_GetPtStat(pt) == ADXF_STAT_READEND;
}

/* Blocks until the partition directory has been read. */
s32 File_WaitPartition(s32 pt) {
    while (ADXF_GetPtStat(pt) != ADXF_STAT_READEND) {
        ADXM_ExecMain();
    }
    return 1;
}

/* Like File_WaitPartition, but gives up after 2400 polls. */
void File_WaitPartitionTimeout(s32 pt) {
    s32 i;

    for (i = 0; i < 2400; i++) {
        if (ADXF_GetPtStat(pt) == ADXF_STAT_READEND) {
            break;
        }
        ADXM_ExecMain();
    }
}

/* Brings up the whole file layer: CRI, partitions 0 and 1, the request queue. */
void File_Init(void) {
#if defined(PORT_PS3)
    extern void Port_StageTrace(const char *what);
    /* These partition names are stored as 32-bit PS2 pointers in the game data table.
       Pass native PPU string literals to the PS3 AFS-folder backend instead. */
    {   /* File_InitAdx's heap blocks, taken although nothing here uses them: what comes after is then at the same
           addresses as in every other build */
        s32 i;

        gAdxFcacheParam.buf = Heap_Alloc(0x190, 0x20, 0, HEAP_ANY);
        for (i = 0; i < FILE_PT_COUNT; i++) {
            gAfsPartitionTbl[i].info = Heap_Alloc(gAfsPartitionTbl[i].infoSize, 0x20, 0, HEAP_ANY);
        }
        for (i = 0; i < ADX_PLAYER_COUNT; i++) {
            gAdxPlayerTbl[i].work = Heap_Alloc(gAdxPlayerTbl[i].workSize, 0x20, 0, HEAP_ANY);
        }
    }
    Port_StageTrace("File_Init: loading partition 0");
    ADXF_LoadPartitionNw(0, "pzs3us0.afs", NULL, NULL);
    Port_StageTrace("File_Init: loading partition 1");
    ADXF_LoadPartitionNw(1, "pzs3us1.afs", NULL, NULL);
    Port_StageTrace("File_Init: initializing request queue");
    File_InitRequests();
    /* The PS3 path does not go through File_InitAdx, which is where the PS2 build registers the vblank
       handler. Without it gVsyncCount never advances and Gfx_EndFrame(2) (the movie player) spins forever;
       the menus use Gfx_EndFrame(1), which waits at most once and so never noticed. */
    Vsync_InstallHandler();
    Port_StageTrace("File_Init: ready");
#else
    File_InitAdx();
    File_LoadPartition1();
#endif
}

/* Sets up the CRI file system and players, loads partition 0 and resets the request queue. */
void File_InitAdx(void) {
    AdxDvdFsParam *dvd = &gAdxDvdFsParam;
    AdxFcacheParam *fc;
    AfsPartition *part;
    AdxPlayer *player;
    s32 i;

    memset(dvd, 0, sizeof(AdxDvdFsParam));
    dvd->rootDir = gFileRootDir;
    ADXPS2_SetupDvdFs(dvd);

    fc = &gAdxFcacheParam;
    memset(fc, 0, sizeof(AdxFcacheParam));
    fc->dirFile = gFileDirName;
    fc->maxFiles = 0x10;
    fc->bufSize = 0x190;
    fc->buf = Heap_Alloc(0x190, 0x20, 0, HEAP_ANY);
    ADXPS2_LoadFcacheDvd(fc);

    ADXPS2_SetupThrd(NULL, 0);
    ADXT_Init();
    Vsync_InstallHandler();
    ADXERR_EntryErrFunc(File_AdxErrorCallback, NULL);

    part = gAfsPartitionTbl;
    for (i = 0; i < FILE_PT_COUNT; i++, part++) {
        part->info = Heap_Alloc(part->infoSize, 0x20, 0, HEAP_ANY);
    }
    player = gAdxPlayerTbl;
    for (i = 0; i < ADX_PLAYER_COUNT; i++, player++) {
        player->work = Heap_Alloc(player->workSize, 0x20, 0, HEAP_ANY);
        player->adxt = ADXT_Create(2, player->work, player->workSize);
        ADXT_SetReloadSct(player->adxt, player->reloadSct);
        ADXT_SetSvrFreq(player->adxt, 30);
    }

    File_LoadPartitionNw(0);
    File_WaitPartition(0);
    File_InitRequests();
}

/* Loads the directory of partition 1 and waits for it. */
void File_LoadPartition1(void) {
    File_LoadPartitionNw(1);
    File_WaitPartition(1);
}

/* Empty stub called once per frame by three frame loops. */
void File_Stub264D90(void) {
}

/* Waits until `count` vblanks have passed since the last call (always at least one), then restarts the count. */
void Vsync_Wait(u32 count) {
    s32 waited = 0;

    while (gVsyncCount < count - 1) {
        ADXM_WaitVsync();
        waited = 1;
    }
    if (gVsyncCount < count || !waited) {
        ADXM_WaitVsync();
    }
    gVsyncCount = 0;
}

/* Identifies the inserted disc by its boot file: 0..2 = Tenkaichi 1/2/3, -1 other PS2 DVD, -2 still detecting, -3 not a PS2 DVD. */
s32 Disc_Identify(void) {
    u8 file[0x24];
    s32 result;
    u32 i;

    switch (sceCdGetDiskTypeSafe()) {
    case 1:
        result = -2;
        break;
    case 0x14:
        result = -1;
        break;
    default:
        result = -3;
        break;
    }
    if (result == -1) {
        for (i = 0; i < 3; i++) {
            if (sceCdSearchFile(file, gDiscExeNameTbl[i]) == 1) {
                result = i;
                break;
            }
        }
    }
    return result;
}

/* Maps the drive status to 0..6 (stop, tray open, spin, read, pause, seek, other) and returns 7 when there is no disc. */
s32 Disc_GetDriveState(void) {
    s32 state;

    switch (sceCdStatus()) {
    case 0:
        state = 0;
        break;
    case 1:
        state = 1;
        break;
    case 2:
        state = 2;
        break;
    case 6:
        state = 3;
        break;
    case 10:
        state = 4;
        break;
    case 18:
        state = 5;
        break;
    case 0x20:
    default:
        state = 6;
        break;
    }
    if (state != 1 && state != 6) {
        if (sceCdGetDiskTypeSafe() == 0) {
            state = 7;
        }
    }
    return state;
}

/* Unused stub that returns 0. */
s32 File_Stub264F70(void) {
    return 0;
}

/* Empties the request queue: every entry goes to the free list. */
void File_InitRequests(void) {
    FileReqQueue *queue = &gFileReq;
    List *free = &queue->free;
    FileReq *req;
    s32 i;

    List_Init(free);
    List_Init(&queue->pending);
    req = queue->entries;
    for (i = 0; i < FILE_REQ_MAX; i++, req++) {
        req->flags = 0;
        List_PushBack(free, &req->node);
    }
    queue->state = FILE_QUEUE_IDLE;
    queue->adxf = NULL;
}

/* Reads a whole file and waits for it; opens by name when id < 0, allocates the buffer when buf is NULL. */
void *File_LoadSyncEx(s32 id, char *name, void *buf, s32 unused) {
    ADXF adxf;
    s32 sectors;
    void *dst;

    do {
        if (id >= 0) {
            adxf = File_OpenById(id);
        } else {
            adxf = ADXF_Open(name, NULL);
        }
    } while (adxf == NULL);
#if defined(PORT_PS3)
    {
        extern void Port_StageTracePtr(const char *what, const void *ptr);
        Port_StageTracePtr("File_LoadSync: opened", adxf);
    }
#endif

    sectors = ADXF_GetFsizeSct(adxf);
#if defined(PORT_PS3)
    {
        extern void Port_StageTraceInt(const char *what, long value);
        Port_StageTraceInt("File_LoadSync: sectors", sectors);
    }
#endif
    dst = buf;
    if (buf == NULL) {
        dst = Heap_Alloc(sectors * FILE_SECTOR_SIZE, 0x40, 0, HEAP_ANY);
    }
#if defined(PORT_PS3)
    {
        extern void Port_StageTracePtr(const char *what, const void *ptr);
        Port_StageTracePtr("File_LoadSync: buffer", dst);
    }
#endif
    while (ADXF_ReadNw(adxf, sectors, dst) != sectors) {
    }
#if defined(PORT_PS3)
    {
        extern void Port_StageTrace(const char *what);
        Port_StageTrace("File_LoadSync: read done");
    }
#endif
    do {
        ADXM_ExecMain();
    } while (ADXF_GetStat(adxf) != ADXF_STAT_READEND);
    ADXF_Close(adxf);
#if defined(PORT_PS3)
    {
        extern void Port_StageTrace(const char *what);
        Port_StageTrace("File_LoadSync: closed");
    }
    Port_FileToNative(id, dst, sectors * FILE_SECTOR_SIZE);
#endif
    buf = dst;
    return buf;
}

/* Returns 1 while the request queue is working on a batch. */
s32 File_IsBusy(void) {
    return gFileReq.state != FILE_QUEUE_IDLE;
}

/* Number of requests not finished yet. */
s32 File_GetPendingCount(void) {
    return List_GetCount(&gFileReq.pending);
}

/* Aborts the batch in progress: stops the read, frees the buffers the queue allocated, drops every pending request. */
void File_CancelRequests(void) {
    FileReqQueue *queue = &gFileReq;
    FileReq *req;

    if (File_IsBusy()) {
        if (queue->adxf != NULL) {
            ADXF_Stop(queue->adxf);
            ADXF_Close(queue->adxf);
        }
        for (req = (FileReq *)List_GetHead(&queue->pending); req != NULL; req = (FileReq *)List_GetNext(&req->node)) {
            if (req->flags & FILE_REQ_OWNS_BUF) {
                Heap_Free(req->buf);
            }
            req->flags = 0;
        }
    }
    queue->state = FILE_QUEUE_IDLE;
    queue->adxf = NULL;
    List_AppendList(&queue->free, &queue->pending);
}

/* Queues an asynchronous read of file `id`; allocates the buffer when buf is NULL. Returns the buffer. */
void *File_Request(s32 id, void *buf) {
    FileReqQueue *queue = &gFileReq;
    s32 flags = 0;
    ADXF adxf;
    s32 sectors;
    void *dst;
    FileReq *req;

    do {
        adxf = File_OpenById(id);
    } while (adxf == NULL);

    sectors = ADXF_GetFsizeSct(adxf);
    dst = buf;
    if (buf == NULL) {
        dst = Heap_Alloc(sectors * FILE_SECTOR_SIZE, 0x40, 0, HEAP_ANY);
        flags = FILE_REQ_OWNS_BUF;
    }
    ADXF_Close(adxf);

    req = (FileReq *)List_PopFront(&queue->free);
    req->flags = flags;
    req->id = id;
    req->sectors = sectors;
    req->buf = dst;
    List_PushBack(&queue->pending, &req->node);
    buf = dst;
    return buf;
}

/* Advances the request queue by one step; returns 1 when every request has been read. */
s32 File_UpdateRequests(void) {
    FileReqQueue *queue = &gFileReq;
    s32 done = 0;
    List *pending;
    FileReq *req;
    FileReq *entry;
    s32 i;

    if (File_GetPendingCount() == 0) {
        return 1;
    }
    pending = &queue->pending;
    req = (FileReq *)List_GetHead(pending);
    switch (queue->state) {
    case FILE_QUEUE_IDLE:
        queue->state = FILE_QUEUE_OPEN;
        entry = queue->entries;
        for (i = 0; i < FILE_REQ_MAX; i++, entry++) {
            entry->flags &= ~FILE_REQ_DONE;
        }
        /* fallthrough */
    case FILE_QUEUE_OPEN:
#if defined(PORT_PS3)
        {
            extern void Port_StageTraceInt(const char *what, long value);
            Port_StageTraceInt("File: request", req->id);
        }
#endif
        queue->adxf = File_OpenById(req->id);
        if (queue->adxf != NULL) {
            queue->state = FILE_QUEUE_READ;
        }
        break;
    case FILE_QUEUE_READ:
        if (ADXF_ReadNw(queue->adxf, req->sectors, req->buf) == req->sectors) {
            queue->state = FILE_QUEUE_WAIT;
        }
        break;
    case FILE_QUEUE_WAIT:
        if (ADXF_GetStat(queue->adxf) == ADXF_STAT_READEND) {
            ADXF_Close(queue->adxf);
            queue->adxf = NULL;
            queue->state = FILE_QUEUE_NEXT;
        }
        break;
    case FILE_QUEUE_NEXT:
#if defined(PORT_PS3)
        Port_FileToNative(req->id, req->buf, req->sectors * FILE_SECTOR_SIZE);
#endif
        req->flags |= FILE_REQ_DONE;
        List_Remove(pending, &req->node);
        List_PushBack(&queue->free, &req->node);
        if (File_GetPendingCount() > 0) {
            queue->state = FILE_QUEUE_OPEN;
        } else {
            queue->state = FILE_QUEUE_IDLE;
            done = 1;
        }
        break;
    }
    return done;
}

/* Size of file `id` in bytes, rounded up to whole sectors. */
s32 File_GetSize(s32 id) {
    ADXF adxf;
    s32 sectors;

    do {
        adxf = File_OpenById(id);
    } while (adxf == NULL);
    sectors = ADXF_GetFsizeSct(adxf);
    ADXF_Close(adxf);
    return sectors * FILE_SECTOR_SIZE;
}

/* Blocking read of a file given by path instead of id. */
void *File_LoadSyncByName(char *name, void *buf, s32 unused) {
    return File_LoadSyncEx(-1, name, buf, unused);
}

/* Blocking read of file `id`; allocates the buffer when buf is NULL. */
void *File_LoadSync(s32 id, void *buf, s32 unused) {
    return File_LoadSyncEx(id, NULL, buf, unused);
}

/* Returns the request queue. */
FileReqQueue *File_GetRequestQueue(void) {
    return &gFileReq;
}

/* Opens file `id`, translating the global id into (partition, index). */
ADXF File_OpenById(s32 id) {
    return ADXF_OpenAfs(id <= 0 ? 0 : id < FILE_PT2_FIRST_ID ? 1 : 2,
                        id <= 0 ? id : id < FILE_PT2_FIRST_ID ? id - FILE_PT1_FIRST_ID : id - FILE_PT2_FIRST_ID);
}

/* Starts streaming file `id` on an ADXT player, with the same id translation as File_OpenById. */
void File_StartAdxById(ADXT_HN adxt, s32 id) {
    ADXT_StartAfs(adxt, id <= 0 ? 0 : id < FILE_PT2_FIRST_ID ? 1 : 2,
                  id <= 0 ? id : id < FILE_PT2_FIRST_ID ? id - FILE_PT1_FIRST_ID : id - FILE_PT2_FIRST_ID);
}
