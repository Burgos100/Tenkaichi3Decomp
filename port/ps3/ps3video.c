/*
 * CPU-to-RSX scanout for the software GS path.
 *
 * The game still produces an XRGB frame in the GS reference renderer. This module scales
 * that 512 x 448 picture to the display buffer's picture rectangle and flips it with
 * VSync. The RSX blit engine does the scaling from a mapped main-memory copy of the frame;
 * a plain PPU nearest-neighbour loop remains as the fallback when the engine or the mapping
 * is unavailable (present_blit=0 forces it).
 */
#include <malloc.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <ppu_intrinsics.h>
#include <rsx/rsx.h>
#include <rsx/mm.h>
#include <sys/memory.h>
#include <sys/systime.h>
#include <sysmodule/sysmodule.h>
#include <sysutil/sysutil.h>
#include <sysutil/video.h>
#include "ps3_config.h"
#include "ps3draw.h"
#include "ps3video.h"
#include "ps3parts.h"

/* The RSX sees main memory through the LV2 page tables, and it needs the buffer's pages mapped by
   sys_mmapper with 1 MB pages and ANY access rights. That is what PSL1GHT's own newlib heap uses, but
   this port replaced newlib's sbrk with a BSS arena (ps3memory.c), so the buffers that the RSX reads
   are mapped here directly instead of sitting in the ELF's .bss (64 KB pages, PPU access only). */
#define RSX_IO_SIZE (8u * 1024u * 1024u)
#define RSX_CMD_SIZE (RSX_IO_SIZE - VIDEO_SPARE_SIZE) /* the rest: Port_Ps3VideoSpare */

static gcmContextData *sContext;
static void *sIoBuffer;
static uint32_t *sDisplay[4]; /* (two, four with fps60) */
static int sFps60Room;        /* there are four, so fps60 can be */
static uint32_t sDisplayOffset[4];
static uint32_t sWidth, sHeight, sPitch;
static uint8_t sFront;
static uint8_t sFlipPending;

enum { ALONE_US = 250000, ALONE_MOST_US = 4000000, SPARE_STEPS = 30 };

/* fps60: a step of the game can have two pictures, the one between it and the last (gs_interp3d.c) and, a blank later,
   its own. It is the RSX that waits for the display, among its commands, and the PPU goes on: what is on the screen and
   what comes next are the last two flipped, and there are two buffers more to draw in. */
extern int Port_Setting(const char *name, int def);
static int sFps60;
static int sSteady;        /* the game's steps last two blanks: there is room for a picture between */
static uint8_t sBefore;    /* flipped before sFront */
static int sBetween = -1;  /* the buffer of the picture between, if this step has one */
static int sHadBetween;    /* the last step had */
static uint32_t sPicture;  /* the steps handed to the RSX */
static uint32_t sFlips;    /* the flips among its commands */
static int64_t sRestUs;    /* what the RSX takes for the last part of a step with two pictures */
static uint64_t sSentAt;   /* when the last step was handed to the RSX, */
static int64_t sStepUs;    /* and how long one takes of late: with two pictures it must still be two blanks, */
static int sCaptureFrom = -1; /* no captures before this present */
static int sSpare;         /* the steps, one after another, that had time to spare */
static uint64_t sAloneTo;  /* or there is none between until then: */
static uint64_t sAloneUs = ALONE_US; /* twice as long each time that it was in vain */
uint32_t gVideoAlone[4];   /* the steps without: the game's have not settled, that rest, one that came late, no way to make it */
#define LABEL(i) (*(vu32 *)gcmGetLabelAddress(i))
#define LABEL_FLIP 1       /* the system's own: not 0 from a flip's command until it is on the screen */
#define LABEL_DRAWN 64     /* sPicture, once the RSX has drawn it */
#define LABEL_FLIPPED 65   /* sFlips, once the RSX has come to it */
#define STAMP_REST 4       /* the RSX begins what it is given at a step's end (after the two pairs) */

/* The command ring's geometry. The firmware's fragment callback wraps the ring with a
   jump, and that wrap leaves the RSX waiting in this stack, so the frame boundary
   restarts the ring from its first fragment before it can wrap. */
static uint32_t *sCmdFirst;
static uint32_t *sCmdEnd;
static uint32_t sCmdFirstOff;
static uint32_t sRefSeq;

/* Waits for the flip queued by the previous present. The 2D backend calls this at the start of a
   frame, before it reuses the vertex ring or resets the texture cache: once the flip has been
   displayed, the RSX has consumed every draw of the previous frame. */
void Port_Ps3VideoWaitFlip(void);
uint32_t Port_Ps3VideoFinish(void);
static uint8_t sRsxBack; /* the display buffer the RSX 2D backend is presenting into */
static int sCaptureNext;
static int sCaptureEvery = -1; /* test_capture_every: dump one frame every N presents (0 = off) */
static int sPresentCount;      /* frames put on screen, by either present path */
static int sDumpCount;         /* BMPs written by the test harness */
static int sExitAfter = -1;    /* test_exit_after: exit before capture on present N (0 = off) */

/* The RSX blit engine can scale a picture from main memory into a display buffer, which is much cheaper
   than the PPU loop below (that loop writes every destination pixel through the RSX mapping). Its source
   must be a 1 MB-aligned main-memory block, so the frame is copied here first. present_blit=0 forces the
   PPU path. */
#define VIDEO_SCALE_BUF_SIZE (1024u * 1024u)
static void *sScaleBuf;
static uint32_t sScaleOffset;
static int sScaleMapped; /* 0: not tried, 1: mapped, -1: unavailable */
static int sPresentBlit = -1;
static int sFpsLog = -1; /* test_fps_log: report the real presented-frame rate */
/* test_perf_log: the RING/command-buffer diagnostics (development only; one HDD write per line). */
static int video_perf_log_on(void) {
    static int on = -1;

    if (on < 0) {
        extern int Port_Setting(const char *name, int def);

        on = Port_Setting("test_perf_log", 0) != 0;
    }
    return on;
}
static int sFpsUnlock = -1; /* fps_unlock: performance tests, no flip and no wait for one */
static int sNoRingRestart = -1; /* test_no_ring_restart: let the firmware wrap the command ring */
static int sRingNoWait = -1;    /* test_ring_nowait: jump the ring without the reference/get waits */
static int sWaitTimeoutMs = -1; /* test_wait_timeout_ms: bound a flip wait so a stall is reported */
static int sTraceVideo = -1; /* test_video_trace: bootlog markers for the first presents */
static int sRsxWaitFlip = -1; /* test_rsx_waitflip: restore the RSX-side flip wait for an A/B run */
/* test_fps_log: where a frame's time goes, in timebase ticks. `flipwait` is the wait for the previous
   flip (the display's blank); `outside` is everything between one present and the next (the game's work
   and its own pacing sleeps); `present` is the rest of this call (the de-swizzle's copy, the blit and
   the flip's submission). */
static uint64_t sFlipWaitTb, sOutsideTb, sPresentTb, sPrevPresentEndTb;
/* The RSX's own time: it notes its clock where a frame's commands begin and where they end, in two pairs of reports
   that take turns. The commands go to it all at once with the flip, so the difference is the drawing alone. */
static uint64_t sRsxNs;
static uint32_t sRsxPictures;
static uint32_t sStampPair;
/* And, for the console test's log, where each section of them begins, with the pixels drawn until then: in one picture of
   four, as the PPU reads video memory slowly, and not with fps60, which has the RSX go through the commands twice. */
#define STAMP_SECTIONS 16
#define SECTIONS 500
volatile uint64_t gRsxSecNs[SECS], gRsxSecPixels[SECS];
volatile uint32_t gRsxSecPictures;
static uint8_t sSection[2][SECTIONS];
static uint32_t sSections[2];
static int sSectionsOn, sMeasured;
static uint32_t sPicturesSent;

/* The processor timebase: cheap enough to read every frame, and the same clock the PROF counters use. */
static uint64_t video_timebase(void) {
    uint32_t hi, lo;

    __asm__ __volatile__("mftbu %0; mftb %1" : "=r"(hi), "=r"(lo));
    return ((uint64_t)hi << 32) | lo;
}

/* Since the start: the wait for flips, the RSX's drawing and the pictures it was for (ps3diag.c). */
void Port_Ps3VideoTimes(uint64_t *waitNs, uint64_t *rsxNs, uint32_t *pictures) {
    *waitNs = sFlipWaitTb * 10000u / (sysGetTimebaseFrequency() / 100000u);
    *rsxNs = sRsxNs;
    *pictures = sRsxPictures;
}

void Port_Ps3VideoCaptureNext(void) {
    sCaptureNext = 1;
}

/* A line in USRDIR/bootlog.txt: a retail console has no stderr, so a failed launch has to leave the
   reason on the disc. */
extern void Port_BootLog(const char *msg);

static void video_logf(const char *fmt, ...) {
    char line[256];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    Port_BootLog(line);
}

/* Bring-up trace: the stages of each present with the time since the previous stage. The
   delta says which call blocks: the flip wait, rsxFinish, the ring jump, the present quad,
   or the game's own work between two presents. *//* test_timeline: absolute marks (ms since the first mark) for the menu perf window, so the vblank
   grid, the flip wait and the submit can be put on one line. Temporary. */
void Port_TimelineMark(const char *what) {
    static int on = -1;
    static uint64_t first;

    if (on < 0) {
        extern int Port_Setting(const char *name, int def);

        on = Port_Setting("test_timeline", 0) != 0;
    }
    if (!on || sPresentCount < 560u || sPresentCount > 800u) {
        return;
    }
    {
        uint64_t now = video_timebase();
        uint64_t freq = sysGetTimebaseFrequency();

        if (first == 0) {
            first = now;
        }
        fprintf(stderr, "TL p=%d t=%.2fms %s\n", sPresentCount,
                (double)(now - first) * 1000.0 / (double)freq, what);
        fflush(stderr);
    }
}

static int video_trace_enabled(void) {
    if (sTraceVideo < 0) {
        extern int Port_Setting(const char *name, int def);

        sTraceVideo = Port_Setting("test_video_trace", 0) != 0;
    }
    return sTraceVideo;
}

static void video_trace(const char *what) {
    static uint64_t lastTb;
    uint64_t now;
    unsigned ms;

    if (!video_trace_enabled()) {
        return;
    }
    now = video_timebase();
    ms = lastTb != 0 ? (unsigned)((now - lastTb) * 1000u / sysGetTimebaseFrequency()) : 0u;
    lastTb = now;
    if (sPresentCount <= 200) {
        video_logf("vid: trace %d +%ums %s", sPresentCount, ms, what);
    }
}

/* The RSX command FIFO and its reference counter around a blocking finish. Put/get tell whether the
   RSX has consumed the stream, ref is the value rsxFinish waits for, and flip is the guest-visible
   flip state the PPU side has already observed. */
static void video_trace_finish(const char *what) {
    gcmControlRegister *ctrl;

    if (!video_trace_enabled() || sPresentCount > 200) {
        return;
    }
    ctrl = gcmGetControlRegister();
    video_logf("vid: trace %d finish %s put=%08x get=%08x ref=%08x flip=%u", sPresentCount, what,
               (unsigned)ctrl->put, (unsigned)ctrl->get, (unsigned)ctrl->ref,
               (unsigned)gcmGetFlipStatus());
}

/* The RSX-side wait is a diagnostic A/B only: gcmResetFlipStatus on the PPU can re-arm the RSX's
   flip semaphore after it has already seen the flip, leaving it waiting for a later flip that the
   blocked PPU cannot queue. The PPU wait in Port_Ps3VideoWaitFlip is what keeps the buffers safe. */
static void video_queue_waitflip(void) {
    if (sRsxWaitFlip < 0) {
        extern int Port_Setting(const char *name, int def);

        sRsxWaitFlip = Port_Setting("test_rsx_waitflip", 0) != 0;
    }
    if (sRsxWaitFlip) {
        gcmSetWaitFlip(sContext);
        video_trace("gcmSetWaitFlip queued");
    }
}

/* ---- shutdown ----------------------------------------------------------------------------------------
 * Closing the game has two paths: the port's own Exit choice (exit(0)) and the XMB's Quit Game. The XMB does
 * not kill the process behind its back: it sends SYSUTIL_EXIT_GAME to the callback registered here, and the
 * application has to poll for it (sysUtilCheckCallback) and leave. Neither path used to run, so the process
 * (and its RSX display/flip state) was torn down while the GPU was still working; on a console that ends in
 * a system error (the triple beep). Quiesce the RSX before sysProcessExit, and poll the system event at every
 * blank and every presented picture. */
static volatile int sSystemExit;
static int sShutdownDone;

static void video_sysutil_callback(u64 status, u64 param, void *userdata) {
    (void)param;
    (void)userdata;
    if (status == SYSUTIL_EXIT_GAME) {
        sSystemExit = 1;
    }
}

static void video_shutdown(void) {
    if (sShutdownDone) {
        return;
    }
    sShutdownDone = 1;
    sysUtilUnregisterCallback(SYSUTIL_EVENT_SLOT0);
    if (sContext != NULL) {
        /* The last frame is normally already waited for (present does it), but an exit can arrive between
           queuing a flip and waiting on it. Drain that flip on the PPU side, then put the FIFO to rest.
           No RSX-side gcmSetWaitFlip here: if no flip is pending it would never complete, and the display
           flip is independent of the command stream anyway. */
        Port_Ps3VideoWaitFlip();
        rsxSetWaitForIdle(sContext);
        Port_Ps3VideoFinish();
        video_logf("vid: RSX stopped for exit");
        sContext = NULL;
    }
}

/* Bring-up heartbeat: if the game stops logging frames, this says whether the PPU loop is still
   alive and being polled, or blocked in the video path. One line a second, trace runs only. */
static void video_heartbeat(void) {
    static int enabled = -1;
    static uint64_t last;
    uint64_t now;

    if (enabled < 0) {
        extern int Port_Setting(const char *name, int def);

        enabled = Port_Setting("test_video_trace", 0) != 0;
    }
    if (!enabled) {
        return;
    }
    now = video_timebase();
    if (last == 0) {
        last = now;
        return;
    }
    if (now - last >= sysGetTimebaseFrequency()) {
        last = now;
        video_logf("vid: alive (presents %u)", sPresentCount);
    }
}

/* Called every game blank and every present: the system menu's Quit Game must be answered by the app. */
void Port_Ps3VideoPoll(void) {
    if (Port_OnDrawThread()) {
        return; /* the program ends on the game's thread, at its next blank, with nothing being drawn */
    }
    video_heartbeat();
    sysUtilCheckCallback();
    if (sSystemExit) {
        video_logf("vid: the system asked the game to exit");
        exit(0); /* atexit runs video_shutdown: the GPU is idle before the process goes */
    }
}

/* LV2's address allocator works in 256 MB spans (PSL1GHT's sbrk asks for exactly that), so one span is
   reserved here and the RSX buffers are mapped into it one by one. The span is address space only: the
   pages are mapped from system memory when they are actually needed. */
#define VIDEO_LV2_SPAN (256u * 1024u * 1024u)

static sys_mem_addr_t sLv2Base;
static int sLv2Area;

static int video_lv2_area(void) {
    sys_mem_addr_t base = 0;
    s32 ret;

    if (sLv2Area) {
        return 1;
    }
    ret = sysMMapperAllocateAddress(VIDEO_LV2_SPAN, SYS_MEMORY_PAGE_SIZE_1M |
                                        SYS_MEMORY_ACCESS_RIGHT_ANY, 0, &base);
    video_logf("vid: lv2 span=0x%x ret=0x%x", (unsigned)base, (unsigned)ret);
    if (ret != 0) {
        return 0;
    }
    sLv2Base = base;
    sLv2Area = 1;
    return 1;
}

/* A buffer the RSX can reach: 1 MB pages, any access right, mapped by the LV2 memory mapper. This is
   what PSL1GHT's sbrk constructor does for the newlib heap. Returns NULL when the host refuses the
   mapping. */
static void *video_lv2_alloc(size_t size, const char *what) {
    sys_mem_addr_t mapped = 0;
    sys_mem_id_t mem_id = 0;
    s32 ret;

    if (!video_lv2_area()) {
        return NULL;
    }
    ret = sysMMapperAllocateMemory(size, SYS_MEMORY_PAGE_SIZE_1M, &mem_id);
    video_logf("vid: %s memory id=%u ret=0x%x", what, (unsigned)mem_id, (unsigned)ret);
    if (ret != 0) {
        return NULL;
    }
    ret = sysMMapperSearchAndMap(sLv2Base, mem_id, SYS_MEMORY_PROT_READ_WRITE, &mapped);
    video_logf("vid: %s map=0x%x ret=0x%x", what, (unsigned)mapped, (unsigned)ret);
    if (ret != 0) {
        (void)sysMMapperFreeMemory(mem_id);
        return NULL;
    }
    return (void *)(uintptr_t)mapped;
}

typedef struct {
    uint8_t id;
    uint16_t width;
    uint16_t height;
} video_mode;

/* The dimensions of the standard modes, in case the system query is unavailable. */
static const video_mode sVideoModes[] = {
    { VIDEO_RESOLUTION_1080, 1920, 1080 },
    { VIDEO_RESOLUTION_720, 1280, 720 },
    { VIDEO_RESOLUTION_480, 720, 480 },
    { VIDEO_RESOLUTION_576, 720, 576 },
};

static int video_mode_size(uint8_t id, uint32_t *width, uint32_t *height) {
    videoResolution resolution;
    unsigned i;

    if (videoGetResolution(id, &resolution) == 0 && resolution.width != 0 && resolution.height != 0) {
        *width = resolution.width;
        *height = resolution.height;
        return 1;
    }
    for (i = 0; i < sizeof(sVideoModes) / sizeof(sVideoModes[0]); i++) {
        if (sVideoModes[i].id == id) {
            *width = sVideoModes[i].width;
            *height = sVideoModes[i].height;
            return 1;
        }
    }
    return 0;
}

static void video_add_mode(uint8_t *modes, unsigned *count, uint8_t id) {
    unsigned i;

    if (id == VIDEO_RESOLUTION_UNDEFINED) {
        return;
    }
    for (i = 0; i < *count; i++) {
        if (modes[i] == id) {
            return;
        }
    }
    if (*count < 8) {
        modes[(*count)++] = id;
    }
}

/* video_mode=1..4 in bt3_settings.txt starts with 720p, 1080p, 480p or 576p instead of the boot mode.
   The default is 720p: the picture the game hands over is 512 x 448, and the console's 1080p mode spends more
   of the frame on the RSX scan-out and leaves less headroom for the menus. video_mode=2 asks for 1080p. */
static uint8_t video_setting_mode(void) {
    extern int Port_Setting(const char *name, int def);

    switch (Port_Setting("video_mode", 1)) {
    case 1: return VIDEO_RESOLUTION_720;
    case 2: return VIDEO_RESOLUTION_1080;
    case 3: return VIDEO_RESOLUTION_480;
    case 4: return VIDEO_RESOLUTION_576;
    default: return VIDEO_RESOLUTION_720;
    }
}

/* Configures one mode and gives the game a pair of display buffers in it. With configure=0 the system's
   current mode is used as-is; that is the last resort when every switch was refused. */
static int video_try_mode(uint8_t id, uint32_t width, uint32_t height, int configure) {
    videoConfiguration config;
    videoState check;
    uint32_t pitch = width * 4;
    uint32_t offset;
    unsigned i;
    int ok = 1;

    if (configure) {
        memset(&config, 0, sizeof(config));
        config.resolution = id;
        config.format = VIDEO_BUFFER_FORMAT_XRGB;
        config.aspect = VIDEO_ASPECT_AUTO;
        config.pitch = pitch;
        rsxSetWaitForIdle(sContext);
        rsxFlushBuffer(sContext);
        if (videoConfigure(VIDEO_PRIMARY, &config, NULL, 0) != 0) {
            video_logf("vid: mode %u configure failed", (unsigned)id);
            return 0;
        }
        video_logf("vid: mode %u configure ok (%ux%u)", (unsigned)id, (unsigned)width, (unsigned)height);
        /* The switch is asynchronous. The PSL1GHT sample re-queries the state before using the buffers,
           so give the system up to a second to finish. */
        memset(&check, 0, sizeof(check));
        for (i = 0; i < 100; i++) {
            if (videoGetState(VIDEO_PRIMARY, 0, &check) == 0 &&
                check.state == VIDEO_STATE_ENABLED &&
                check.displayMode.resolution == id) {
                break;
            }
            usleep(10000);
        }
        video_logf("vid: mode %u state=%u after %u ms", (unsigned)id, (unsigned)check.state, i * 10u);
    }
    sFps60Room = 1;
    for (i = 0; i < 4; i++) {
        sDisplay[i] = (uint32_t *)rsxMemalign(VIDEO_TILE_ALIGN, ((size_t)pitch * height + VIDEO_TILE_ALIGN - 1) & ~(size_t)(VIDEO_TILE_ALIGN - 1));
        if (sDisplay[i] == NULL || rsxAddressToOffset(sDisplay[i], &offset) != 0 ||
            gcmSetDisplayBuffer((uint8_t)i, offset, pitch, width, height) != 0) {
            video_logf("vid: display buffer %u setup failed", i);
            ok = i >= 2; /* (without fps60, then) */
            sFps60Room = 0;
            break;
        }
        sDisplayOffset[i] = offset;
        memset(sDisplay[i], 0, (size_t)pitch * height);
    }
    if (!ok) {
        return 0;
    }
    sWidth = width;
    sHeight = height;
    sPitch = pitch;
    sFront = 0;
    sFlipPending = 0;
    gcmSetFlipMode(GCM_FLIP_VSYNC);
    gcmResetFlipStatus();
    if (gcmSetFlip(sContext, 0) != 0) {
        video_logf("vid: initial flip failed; the first present will retry");
    } else {
        rsxFlushBuffer(sContext);
        video_queue_waitflip();
        sFlipPending = 1;
    }
    video_logf("vid: mode %u ready (%ux%u pitch %u)", (unsigned)id, (unsigned)width,
               (unsigned)height, (unsigned)pitch);
    return 1;
}

int Port_Ps3VideoInit(void) {
    videoState state;
    uint8_t modes[8];
    unsigned count = 0, i;
    uint32_t width = 0, height = 0;
    s32 ret;

    video_logf("vid: enter (cmd %u, io %u)", (unsigned)RSX_CMD_SIZE, (unsigned)RSX_IO_SIZE);
    /* Already loaded in a game process. Duplicate is success, and any other result is only logged: the
       calls below say whether the modules are actually usable. */
    ret = sysModuleLoad(SYSMODULE_SYSUTIL);
    video_logf("vid: sysutil load=0x%x", (unsigned)ret);
    ret = sysUtilRegisterCallback(SYSUTIL_EVENT_SLOT0, video_sysutil_callback, NULL);
    video_logf("vid: sysutil callback=0x%x", (unsigned)ret);
    ret = sysModuleLoad(SYSMODULE_GCM_SYS);
    video_logf("vid: gcm load=0x%x", (unsigned)ret);

    sIoBuffer = video_lv2_alloc(RSX_IO_SIZE, "io");
    if (sIoBuffer == NULL) {
        video_logf("vid: no memory for the RSX");
        return -1;
    }
    sScaleBuf = video_lv2_alloc(VIDEO_SCALE_BUF_SIZE, "scale");

    ret = rsxInit(&sContext, RSX_CMD_SIZE, RSX_IO_SIZE, sIoBuffer);
    video_logf("vid: rsxInit ret=0x%x ctx=0x%x", (unsigned)ret, (unsigned)(uintptr_t)sContext);
    if (ret != 0 || sContext == NULL) {
        /* GCM can already be up when the launcher or an overlay initialised it: take over that
           context instead of initialising the FIFO again. */
        rsxSetDefaultCommandBuffer(&sContext);
        video_logf("vid: default ctx=0x%x", (unsigned)(uintptr_t)sContext);
        if (sContext == NULL) {
            /* The same imported entry point through the older wrapper: one retry, then give up. */
            ret = gcmInitBody(&sContext, RSX_CMD_SIZE, RSX_IO_SIZE, sIoBuffer);
            video_logf("vid: gcmInitBody ret=0x%x ctx=0x%x", (unsigned)ret,
                       (unsigned)(uintptr_t)sContext);
            if (ret != 0 || sContext == NULL) {
                video_logf("vid: RSX init failed");
                return -1;
            }
            rsxHeapInit();
        }
    }
    video_logf("vid: RSX ready");
    /* The first fragment starts after the 4 KB init area; later fragments are the full
       32 KB. Remember the ring's first word and its physical end so the frame boundary
       can restart the ring before the firmware callback has to wrap it. */
    sCmdFirst = sContext->begin;
    sCmdEnd = sCmdFirst + (RSX_CMD_SIZE / 4u) - (4096u / 4u);
    /* One piece from the start, as after a restart. At the end of a 32 KB fragment the firmware moves `current`, but
       librsx as built keeps the old one: a vertex program or a block of constants would be torn in two there. */
    sContext->end = sCmdEnd;
    if (gcmAddressToOffset(sCmdFirst, &sCmdFirstOff) != 0) {
        sCmdFirstOff = 0x1000;
    }
    video_logf("vid: cmd ring first=%p off=0x%x end=%p", sCmdFirst, (unsigned)sCmdFirstOff, sCmdEnd);
    {
        extern int Port_AspectMilli(void);
        extern int Port_Widescreen(void);
        video_logf("vid: picture aspect=%d/1000 (widescreen=%d)", Port_AspectMilli(),
                   Port_Widescreen());
    }
    atexit(video_shutdown);
    {
        extern int Port_Setting(const char *name, int def);

        /* Read the bench flag here, once the settings file is definitely available: a lazy
           -1 sentinel in a static has proven unreliable in the console's data layout. */
        sFpsLog = Port_Setting("test_fps_log", 0);
        sSectionsOn = Port_Setting("test_console_log", 0);
        LABEL(LABEL_DRAWN) = LABEL(LABEL_FLIPPED) = 0;
    }

    /* The official PSL1GHT sample brings RSX up first and reads the video state afterwards. Doing it in
       this order matters on a console: before GCM is initialised the state can read as disabled. */
    memset(&state, 0, sizeof(state));
    ret = videoGetState(VIDEO_PRIMARY, 0, &state);
    video_logf("vid: state ret=0x%x state=%u mode=%u", (unsigned)ret, (unsigned)state.state,
               (unsigned)state.displayMode.resolution);

    video_add_mode(modes, &count, video_setting_mode());
    if (ret == 0) {
        video_add_mode(modes, &count, state.displayMode.resolution);
    }
    video_add_mode(modes, &count, VIDEO_RESOLUTION_720);
    video_add_mode(modes, &count, VIDEO_RESOLUTION_1080);
    video_add_mode(modes, &count, VIDEO_RESOLUTION_480);
    video_add_mode(modes, &count, VIDEO_RESOLUTION_576);

    for (i = 0; i < count; i++) {
        if (!video_mode_size(modes[i], &width, &height)) {
            video_logf("vid: mode %u has no size", (unsigned)modes[i]);
            continue;
        }
        if (video_try_mode(modes[i], width, height, 1)) {
            return 0;
        }
    }

    /* Every mode was refused. The console is still scanning out the mode it booted in, so set up the
       buffers there and let the game start: a black screen with a log is more useful than an exit. */
    if (ret == 0) {
        uint8_t boot_mode = state.displayMode.resolution != VIDEO_RESOLUTION_UNDEFINED
                                ? state.displayMode.resolution
                                : VIDEO_RESOLUTION_720;
        if (video_mode_size(boot_mode, &width, &height)) {
            video_logf("vid: using boot mode %u without a switch", (unsigned)boot_mode);
            if (video_try_mode(boot_mode, width, height, 0)) {
                return 0;
            }
        }
    }
    video_logf("vid: no display could be set up");
    return -1;
}

/* The scale buffer in the RSX's address space. */
static int video_scale_map(void) {
    if (sScaleMapped == 0) {
        if (sScaleBuf == NULL || gcmMapMainMemory(sScaleBuf, VIDEO_SCALE_BUF_SIZE, &sScaleOffset) != 0) {
            sScaleMapped = -1;
            video_logf("vid: scale blit unavailable (map failed); using the PPU scaler");
            return 0;
        }
        sScaleMapped = 1;
        video_logf("vid: scale blit on (source offset 0x%x)", (unsigned)sScaleOffset);
    }
    return sScaleMapped > 0;
}

/* Scales one frame into the back display buffer with the RSX's blit engine. Returns 0 when the engine or
   the main-memory mapping is unavailable, leaving the PPU loop to do the work. */
static int video_blit_frame(const uint32_t *xrgb, uint32_t width, uint32_t height,
                            uint8_t back, uint32_t dw, uint32_t dh, uint32_t x0, uint32_t y0) {
    gcmTransferScale scale;
    gcmTransferSurface surface;
    size_t bytes;

    if (sPresentBlit < 0) {
        extern int Port_Setting(const char *name, int def);
        sPresentBlit = Port_Setting("present_blit", 1) != 0;
    }
    if (!sPresentBlit) {
        return 0;
    }
    if (!video_scale_map()) {
        return 0;
    }
    bytes = (size_t)width * height * 4;
    if (bytes > VIDEO_SCALE_BUF_SIZE) {
        return 0;
    }
    memcpy(sScaleBuf, xrgb, bytes);

    memset(&scale, 0, sizeof(scale));
    scale.conversion = GCM_TRANSFER_CONVERSION_TRUNCATE;
    scale.format = GCM_TRANSFER_SCALE_FORMAT_X8R8G8B8;
    scale.operation = GCM_TRANSFER_OPERATION_SRCCOPY;
    scale.clipX = (s16)x0;
    scale.clipY = (s16)y0;
    scale.clipW = (u16)dw;
    scale.clipH = (u16)dh;
    scale.outX = (s16)x0;
    scale.outY = (s16)y0;
    scale.outW = (u16)dw;
    scale.outH = (u16)dh;
    scale.ratioX = rsxGetFixedSint32((f32)width / (f32)dw);
    scale.ratioY = rsxGetFixedSint32((f32)height / (f32)dh);
    scale.inW = (u16)width;
    scale.inH = (u16)height;
    scale.inX = 0;
    scale.inY = 0;
    scale.pitch = (u16)(width * 4);
    scale.origin = GCM_TRANSFER_ORIGIN_CORNER;
    scale.interp = GCM_TRANSFER_INTERPOLATOR_LINEAR; /* the 512x448 art upscaled to 720p: the PS2's dither was
                                                        meant to be blurred, and point sampling kept every band
                                                        crisp */
    scale.offset = sScaleOffset;

    memset(&surface, 0, sizeof(surface));
    surface.format = GCM_TRANSFER_SURFACE_FORMAT_A8R8G8B8;
    surface.pitch = (u16)sPitch;
    surface.offset = sDisplayOffset[back];

    rsxSetTransferScaleMode(sContext, GCM_TRANSFER_MAIN_TO_LOCAL, GCM_TRANSFER_SURFACE);
    rsxSetTransferScaleSurface(sContext, &scale, &surface);
    rsxSetWaitForIdle(sContext);
    return 1;
}

static int video_bmp(const char *path, const uint32_t *pixels, uint32_t width, uint32_t height, uint32_t stride_px) {
    uint32_t x;
    FILE *f;
    uint32_t stride = (width * 3 + 3) & ~3u;
    uint32_t data = stride * height;
    uint8_t hdr[54];

    if (pixels == NULL || width == 0 || width > 1920 || height == 0 || stride_px < width || (f = fopen(path, "wb")) == NULL) {
        return 0;
    }
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    hdr[2] = (uint8_t)(54 + data); hdr[3] = (uint8_t)((54 + data) >> 8);
    hdr[4] = (uint8_t)((54 + data) >> 16); hdr[5] = (uint8_t)((54 + data) >> 24);
    hdr[10] = 54;
    hdr[14] = 40;
    hdr[18] = (uint8_t)width; hdr[19] = (uint8_t)(width >> 8);
    hdr[22] = (uint8_t)height; hdr[23] = (uint8_t)(height >> 8);
    hdr[26] = 1;
    hdr[28] = 24;
    hdr[34] = (uint8_t)data; hdr[35] = (uint8_t)(data >> 8);
    hdr[36] = (uint8_t)(data >> 16); hdr[37] = (uint8_t)(data >> 24);
    fwrite(hdr, 1, sizeof(hdr), f);
    {
        uint32_t by;

        for (by = 0; by < height; by++) {
            const uint32_t *src = pixels + (size_t)(height - 1 - by) * stride_px;
            uint8_t row[1920 * 3];

            memset(row, 0, stride);
            for (x = 0; x < width; x++) {
                uint32_t c = src[x];

                /* A BMP stores blue, green, red: the low byte is blue in both layouts. */
                row[x * 3 + 0] = (uint8_t)c;
                row[x * 3 + 1] = (uint8_t)(c >> 8);
                row[x * 3 + 2] = (uint8_t)(c >> 16);
            }
            fwrite(row, 1, stride, f);
        }
    }
    return fclose(f) == 0;
}

/* A picture the RSX drew in its own memory, copied by the RSX: RPCS3 shows the PPU nothing of what is drawn there. As
   many rows at a time as the buffer takes. */
static uint32_t *video_read(uint32_t offset, uint32_t pitch, uint32_t width, uint32_t height) {
    gcmTransferScale scale;
    gcmTransferSurface surface;
    uint32_t *all, y, rows = VIDEO_SCALE_BUF_SIZE / (width * 4);

    if (!video_scale_map() || (all = malloc((size_t)width * height * 4)) == NULL) {
        return NULL;
    }
    memset(&scale, 0, sizeof(scale));
    scale.conversion = GCM_TRANSFER_CONVERSION_TRUNCATE;
    scale.format = GCM_TRANSFER_SCALE_FORMAT_A8R8G8B8;
    scale.operation = GCM_TRANSFER_OPERATION_SRCCOPY;
    scale.clipW = scale.outW = scale.inW = (u16)width;
    scale.ratioX = scale.ratioY = rsxGetFixedSint32(1.0f);
    scale.pitch = (u16)pitch;
    scale.origin = GCM_TRANSFER_ORIGIN_CORNER;
    scale.interp = GCM_TRANSFER_INTERPOLATOR_NEAREST;
    memset(&surface, 0, sizeof(surface));
    surface.format = GCM_TRANSFER_SURFACE_FORMAT_A8R8G8B8;
    surface.pitch = (u16)(width * 4);
    surface.offset = sScaleOffset;
    rsxSetWaitForIdle(sContext);
    for (y = 0; y < height; y += rows) {
        rows = height - y < rows ? height - y : rows;
        scale.clipH = scale.outH = scale.inH = (u16)rows;
        scale.offset = offset + y * pitch;
        rsxSetTransferScaleMode(sContext, GCM_TRANSFER_LOCAL_TO_MAIN, GCM_TRANSFER_SURFACE);
        rsxSetTransferScaleSurface(sContext, &scale, &surface);
        rsxSetWaitForIdle(sContext);
        Port_Ps3VideoFinish();
        memcpy(all + (size_t)y * width, sScaleBuf, (size_t)width * rows * 4);
    }
    return all;
}

void Port_Ps3VideoTestDumpRsx(uint32_t offset, uint32_t pitch, uint32_t width, uint32_t height) {
    uint32_t *all = video_read(offset, pitch, width, height);

    Port_Ps3VideoTestDump("", all, width, height, width);
    free(all);
}

/* The panel's photo: a picture in the log's folder, foto_01.bmp on. Its number; 0: it was not written. */
int Port_Ps3VideoPhoto(uint32_t offset, uint32_t pitch, uint32_t width, uint32_t height) {
    extern const char *Port_LogPath(const char *name);
    uint32_t *all = video_read(offset, pitch, width, height);
    char name[32];
    struct stat st;
    int i, ok = 0;

    for (i = 1; all != NULL && i < 100 && !ok; i++) {
        snprintf(name, sizeof(name), "foto_%02d.bmp", i);
        if (stat(Port_LogPath(name), &st) != 0) {
            ok = video_bmp(Port_LogPath(name), all, width, height, width) ? i : 0;
            break;
        }
    }
    free(all);
    return ok;
}

/* The picture rectangle inside the display buffer: the game's 512 x 448 shape scaled to the screen's aspect.
   The bars outside it are cleared once at init. */
static void video_picture_rect(uint32_t *x, uint32_t *y, uint32_t *w, uint32_t *h) {
    extern int Port_AspectMilli(void);
    uint32_t aspect = (uint32_t)Port_AspectMilli();
    uint32_t dw, dh;

    dh = sHeight;
    dw = (uint32_t)(((uint64_t)sHeight * aspect) / 1000u);
    if (dw > sWidth) {
        dw = sWidth;
        dh = (uint32_t)(((uint64_t)sWidth * 1000u) / aspect);
    }
    *x = (sWidth - dw) / 2;
    *y = (sHeight - dh) / 2;
    *w = dw;
    *h = dh;
}

/* One reference counter for every blocking wait on the RSX: the ring restart, shutdown
   and the backend's capture dumps must not hand out the same value twice. This mirrors
   librsx's rsxFinish (reference, flush, poll ref), but the poll can log the FIFO while it
   waits: a frozen get/ref means the RSX stopped consuming, a moving get means it is slow. */
uint32_t Port_Ps3VideoFinish(void) {
    if (sContext != NULL) {
        gcmControlRegister *ctrl;
        uint32_t ref = ++sRefSeq;
        uint64_t freq, start, next;

        rsxSetReferenceCommand(sContext, ref);
        rsxFlushBuffer(sContext);
        ctrl = gcmGetControlRegister();
        freq = sysGetTimebaseFrequency();
        start = video_timebase();
        next = start + freq / 4u;
        while (ctrl->ref != ref) {
            if (video_trace_enabled() && sPresentCount <= 200) {
                uint64_t now = video_timebase();

                if (now >= next) {
                    video_logf("vid: finish wait ref=%08x now=%08x get=%08x put=%08x +%ums",
                               (unsigned)ref, (unsigned)ctrl->ref, (unsigned)ctrl->get,
                               (unsigned)ctrl->put,
                               (unsigned)((now - start) * 1000u / freq));
                    next = now + freq / 4u;
                }
            }
            usleep(30);
        }
    }
    return sRefSeq;
}

/* Restarts the command ring from its first fragment when the next frame would come close to
   the ring's physical end. The firmware's wrap callback leaves the RSX waiting for a command
   stream that never comes, so the ring must never be allowed to wrap; on the other hand, a
   full idle wait at every frame boundary is a needless serialization point. A frame of the
   busiest menu uses only a few kilobytes of commands, so there this runs once every few
   thousand frames; a fight on a split screen takes up to the two megabytes of the margin
   (gs_rsx3d.c CMD_WORDS). The previous flip has been seen by the PPU, and the reference
   command drains every command queued before it before the jump back to the first word. */
#define RSX_RING_MARGIN_BYTES (2u * 1024u * 1024u)
static uint32_t *sRingPrevFrame;
static uint32_t sRingMaxFrameBytes;

static void video_maintain_command_buffer(void) {
    gcmControlRegister *ctrl;
    uint32_t usedBytes, remainBytes;

    if (sNoRingRestart < 0) {
        extern int Port_Setting(const char *name, int def);

        sNoRingRestart = Port_Setting("test_no_ring_restart", 0) != 0;
    }
    if (sRingNoWait < 0) {
        extern int Port_Setting(const char *name, int def);

        sRingNoWait = Port_Setting("test_ring_nowait", 0) != 0;
    }
    if (sContext == NULL || sCmdFirst == NULL || sContext->current == sCmdFirst) {
        return;
    }
    if (sNoRingRestart) {
        video_trace("ring restart skipped");
        return;
    }
    if (sRingPrevFrame == NULL) {
        sRingPrevFrame = sCmdFirst;
    }
    usedBytes = (uint32_t)(sContext->current - sRingPrevFrame) * 4u;
    if (usedBytes > sRingMaxFrameBytes) {
        sRingMaxFrameBytes = usedBytes;
    }
    sRingPrevFrame = sContext->current;
    remainBytes = (uint32_t)(sCmdEnd - sContext->current) * 4u;
    if (remainBytes > RSX_RING_MARGIN_BYTES) {
        return;
    }
    video_trace("ring restart enter");
    if (!sRingNoWait) {
        video_trace_finish("before");
        Port_Ps3VideoFinish();
        video_trace_finish("after");
        video_trace("ring restart idle");
    }
    *sContext->current = sCmdFirstOff | 0x20000000u; /* jump to the ring's first fragment */
    __sync();
    ctrl = gcmGetControlRegister();
    ctrl->put = sCmdFirstOff;
    if (!sRingNoWait) {
        while (ctrl->get != sCmdFirstOff) {
            usleep(30);
        }
    }
    video_trace("ring restart jumped");
    /* The first fragment is 4 KB shorter than the rest because the ring reserves its
       first 4 KB; this is the shape gcmInitBody leaves the context in. Use the whole
       ring: the old 32 KB window was smaller than a busy transition frame's command
       stream, so a frame could cross the firmware's wrap mid-frame. */
    sContext->begin = sCmdFirst;
    sContext->current = sCmdFirst;
    sContext->end = sCmdEnd;
    sRingPrevFrame = sCmdFirst;
}

/* fps60: the flips that the display has still to make. */
static uint32_t video_flips_left(void) {
    uint32_t left = sFlips - LABEL(LABEL_FLIPPED);

    return left + (LABEL(LABEL_FLIP) != 0);
}

/* fps60: the last step's pictures are not drawn yet or, where a step is one blank and has nothing between, not shown. */
static int video_queued(void) {
    return LABEL(LABEL_DRAWN) != sPicture || (!sSteady && video_flips_left() != 0);
}

/* fps60: a buffer that is neither on the screen nor next, nor `taken`. */
static uint8_t video_free(uint8_t taken) {
    uint8_t i = 0;

    while (i == sFront || i == sBefore || i == taken) {
        i++;
    }
    return i;
}

/* The times and the pixels of a picture's sections, which the RSX has gone through; it ended at `end`. One whose reports
   make no sense is left out (RPCS3 writes some late). */
static void video_sections(uint32_t pair, uint64_t end) {
    static uint64_t at[SECTIONS + 1];
    static uint32_t pixels[SECTIONS + 1];
    uint32_t n = sSections[pair], i;

    for (i = 0; i < n; i++) {
        const volatile gcmReportData *r = gcmGetReportDataAddress(STAMP_SECTIONS + pair * SECTIONS + i);
        at[i] = r->timer;
        pixels[i] = r->value;
    }
    at[n] = end;
    pixels[n] = gcmGetReport(GCM_ZPASS_PIXEL_CNT, pair * 2 + 1);
    for (i = 0; i < n; i++) {
        if (at[i + 1] - at[i] > 1000000000u || pixels[i + 1] - pixels[i] > 0x7FFFFFFFu) {
            return;
        }
    }
    for (i = 0; i < n; i++) {
        gRsxSecNs[sSection[pair][i]] += at[i + 1] - at[i];
        gRsxSecPixels[sSection[pair][i]] += pixels[i + 1] - pixels[i];
    }
    gRsxSecPictures += n != 0;
}

/* Waits for the flip queued by the previous present; see the prototype above. */
void Port_Ps3VideoWaitFlip(void) {
    if (sFlipPending) {
        uint64_t fw0 = video_timebase();
        uint64_t limit = 0;

        Port_TimelineMark("waitflip>");

        if (sWaitTimeoutMs < 0) {
            extern int Port_Setting(const char *name, int def);

            sWaitTimeoutMs = Port_Setting("test_wait_timeout_ms", 0);
        }
        if (sWaitTimeoutMs > 0) {
            limit = (uint64_t)sWaitTimeoutMs * sysGetTimebaseFrequency() / 1000u;
        }
        video_trace("flip wait enter");
        while (sFps60 ? video_queued() : gcmGetFlipStatus() != 0) {
            if (limit != 0 && video_timebase() - fw0 >= limit) {
                video_logf("vid: flip wait timeout after %d ms (status %u)", sWaitTimeoutMs,
                           (unsigned)gcmGetFlipStatus());
                video_trace("flip wait timeout");
                break;
            }
            usleep(200);
        }
        video_trace("flip wait done");
        Port_TimelineMark("waitflip<");
        sFlipWaitTb += video_timebase() - fw0;
        {   /* the pair of the frame now on the screen; the other one's commands are being written */
            uint32_t done = (sStampPair ^ 1) * 2;
            uint64_t ns = gcmGetTimeStamp(done + 1) - gcmGetTimeStamp(done);
            sRsxNs += ns < 1000000000u ? ns : 0;
            sRsxPictures++;
            video_sections(done / 2, gcmGetTimeStamp(done + 1));
        }
        if (!sFps60) {
            gcmResetFlipStatus();
        }
        sFlipPending = 0;
        video_maintain_command_buffer();
    }
}

/* Chooses the display buffer to draw next and applies the frame pacing policy: wait for the previous flip
   before touching a buffer the RSX may still be scanning out, or reuse the front buffer when fps_unlock
   asks for an unthrottled measurement. */
static void video_choose_back(uint8_t *back) {
    if (sFpsUnlock < 0) {
        extern int Port_Setting(const char *name, int def);
        sFpsUnlock = Port_Setting("fps_unlock", 0) != 0;
    }
    if (sFpsUnlock) {
        /* Performance tests: draw into the buffer already on screen and do not flip, so the display's
           vertical blank does not hold the game to 60. Tearing is expected; the rate is what is measured. */
        if (sFlipPending && gcmGetFlipStatus() == 0) {
            gcmResetFlipStatus();
            sFlipPending = 0;
        }
        *back = sFront;
    } else {
        /* Wait on the PPU for the previous flip before touching the buffers again, so a slow frame cannot
           overwrite a picture the RSX is still putting on screen. */
        Port_Ps3VideoWaitFlip();
        *back = sFps60 ? video_free(sFront) : (uint8_t)(sFront ^ 1);
    }
}

/* The RSX writes its clock, in nanoseconds, into the report. (librsx's rsxSetTimeStamp puts the argument a word too
   far, so the RSX takes whatever is there for it.) */
static void video_stamp(uint32_t index) {
    uint32_t *command = sContext->current;

    if (command + 2 <= sContext->end) { /* no room: the frame goes unmeasured */
        command[0] = 1u << 18 | 0x1800u; /* NV4097_GET_REPORT, one argument */
        command[1] = 1u << 24 | index << 4; /* type 1: the time */
        sContext->current = command + 2;
    }
}

/* A piece of video memory laid out in the RSX's own tiles, which it sees and scans out as if it were not; pitch 0: no more.
   The RSX must be idle. 0: done; else it goes on as it was. */
int Port_Ps3VideoTile(int index, uint32_t offset, uint32_t size, uint32_t pitch, int bank) {
    static uint32_t bound;
    int r = 0;

    if (bound & (1u << index)) {
        gcmUnbindTile((u8)index);
        bound &= ~(1u << index);
    }
    if (pitch != 0) {
        size = (size + VIDEO_TILE_ALIGN - 1) & ~(VIDEO_TILE_ALIGN - 1);
        r = gcmGetTiledPitchSize(pitch) != pitch ? -1 : gcmSetTileInfo((u8)index, GCM_LOCATION_RSX, offset, size, pitch, GCM_COMPMODE_DISABLED, 0, (u8)bank);
        if (r == 0 && (r = gcmBindTile((u8)index)) == 0) {
            bound |= 1u << index;
        }
        if (r != 0) {
            video_logf("vid: tile %d (pitch %u) refused: 0x%x", index, (unsigned)pitch, (unsigned)r);
        }
    }
    return r;
}

int Port_Ps3VideoTileScreens(int on) {
    int i, r = 0;

    for (i = 0; i < (sFps60Room ? 4 : 2); i++) {
        r |= Port_Ps3VideoTile(i, sDisplayOffset[i], sPitch * sHeight, on ? sPitch : 0, 0);
    }
    return r;
}

void Port_Ps3VideoSection(int section) {
    uint32_t n = sSections[sStampPair];

    if (sMeasured && n < SECTIONS) {
        if (n == 0) {
            rsxSetZPixelCountEnable(sContext, 1);
        }
        sSection[sStampPair][n] = (uint8_t)section;
        video_stamp(STAMP_SECTIONS + sStampPair * SECTIONS + n);
        sSections[sStampPair] = n + 1;
    }
}

/* fps60: a flip that waits for the one before to be on the screen, and the RSX with it. */
static void video_queue_flip(uint8_t buffer) {
    gcmSetWaitFlip(sContext);
    if (gcmSetFlip(sContext, buffer) != 0) {
        video_trace("gcmSetFlip failed");
    } else {
        sBefore = sFront;
        sFront = buffer;
    }
    rsxSetWriteCommandLabel(sContext, LABEL_FLIPPED, ++sFlips);
}

/* Submits the chosen buffer and, unless fps_unlock is on, waits for the display's blank. */
static int video_flip(uint8_t back) {
    if (sFps60) {
        extern unsigned gPortVBlanks; /* plat_stub.c */
        static unsigned blank[3];
        uint64_t now = sysGetSystemTime();
        int64_t took = (int64_t)(now - sSentAt);

        sSentAt = now;
        sStepUs = sSteady ? (sStepUs * 15 + (took < 50000 ? took : 50000)) / 16 : 33367; /* (a late one or two are no matter) */
        if (sHadBetween && sStepUs > 36500) {
            sAloneUs = now - sAloneTo > 3000000 ? ALONE_US : sAloneUs < ALONE_MOST_US ? sAloneUs * 2 : sAloneUs; /* (it went well for a while) */
            sAloneTo = now + sAloneUs;
            sStepUs = 33367;
        }
        video_stamp(sStampPair * 2 + 1);
        rsxSetWriteBackendLabel(sContext, LABEL_DRAWN, ++sPicture);
        if (sBetween >= 0) {
            video_queue_flip((uint8_t)sBetween);
        }
        video_queue_flip(back);
        rsxFlushBuffer(sContext);
        sHadBetween = sBetween >= 0;
        sBetween = -1;
        sFlipPending = 1;
        sStampPair ^= 1;
        video_stamp(sStampPair * 2);
        sSections[sStampPair] = 0;
        sMeasured = sSectionsOn && !sFps60 && (sPicturesSent++ & 3) == 0;
        blank[0] = blank[1];
        blank[1] = blank[2];
        blank[2] = gPortVBlanks; /* the game's thread counts them, a little sooner or later: two steps together */
        sSteady = blank[2] - blank[0] > 2;
    } else if (!sFpsUnlock) {
        video_trace("gcmSetFlip enter");
        video_stamp(sStampPair * 2 + 1);
        if (gcmSetFlip(sContext, back) != 0) {
            video_trace("gcmSetFlip failed");
            return -1;
        }
        video_trace("gcmSetFlip ok");
        rsxFlushBuffer(sContext);
        video_queue_waitflip();
        video_trace("gcmSetFlip submitted");
        sFlipPending = 1;
        sFront = back;
        sStampPair ^= 1;
        video_stamp(sStampPair * 2);
        sSections[sStampPair] = 0;
        sMeasured = sSectionsOn && !sFps60 && (sPicturesSent++ & 3) == 0;
    } else {
        /* No flip (and so no vertical blank), but the commands still have to reach the RSX or its queue
           fills and the CPU stalls: submit them without waiting. */
        rsxFlushBuffer(sContext);
    }
    return 0;
}

/* ---- RSX 2D backend -------------------------------------------------------------------------------
 * The menu backend draws into its own local-memory 512 x 448 target and presents it with a textured quad
 * into the display's picture rectangle. These entry points keep the display's flip/wait policy in one
 * place; the software present path below uses the same helpers. */
gcmContextData *Port_Ps3VideoContext(void) {
    return sContext;
}

void Port_Ps3VideoPictureRect(uint32_t *x, uint32_t *y, uint32_t *w, uint32_t *h) {
    video_picture_rect(x, y, w, h);
}

/* Waits for the previous flip and returns the back display buffer for the backend's present quad. */
int Port_Ps3VideoBeginRsx(uint32_t *offset, uint32_t *pitch, uint32_t *width, uint32_t *height,
                          uint32_t **pixels) {
    uint8_t back;

    if (sContext == NULL) {
        return -1;
    }
    video_trace("rsx present enter");
    Port_Ps3VideoPoll();
    video_choose_back(&back);
    if (sFps60) {
        if (sHadBetween) { /* (that step is drawn) */
            sRestUs = (int64_t)(gcmGetTimeStamp((sStampPair ^ 1) * 2 + 1) - gcmGetTimeStamp(STAMP_REST)) / 1000;
        }
        video_stamp(STAMP_REST);
    }
    sRsxBack = back;
    if (offset != NULL) *offset = sDisplayOffset[back];
    if (pitch != NULL) *pitch = sPitch;
    if (width != NULL) *width = sWidth;
    if (height != NULL) *height = sHeight;
    if (pixels != NULL) *pixels = sDisplay[back];
    video_trace("rsx present buffer ready");
    return 0;
}

/* Turns fps60 on or off, between two pictures, with nothing left to show. What it is now. */
int Port_Ps3VideoFps60(int on) {
    int i;

    on = on && sFps60Room && Port_Setting("fps_unlock", 0) == 0;
    if (on == sFps60) {
        return on;
    }
    Port_Ps3VideoWaitFlip();
    for (i = 0; sFps60 && video_flips_left() != 0 && i < 1000; i++) {
        usleep(200);
    }
    gcmResetFlipStatus();
    sFps60 = on;
    sBefore = sFront;
    sBetween = -1;
    sSteady = sHadBetween = 0;
    sRestUs = 0;
    sStepUs = 33367;
    sSentAt = sysGetSystemTime();
    sSpare = 0;
    sAloneTo = 0;
    sAloneUs = ALONE_US;
    return on;
}

/* fps60: VIDEO_SPARE_SIZE bytes that the RSX reaches, for commands it is called to. NULL: there can be no fps60. */
uint32_t *Port_Ps3VideoSpare(uint32_t *offset) {
    uint32_t *at = (uint32_t *)((uint8_t *)sIoBuffer + RSX_CMD_SIZE);

    return sFps60Room && gcmAddressToOffset(at, offset) == 0 ? at : NULL;
}

/* fps60: a buffer for the picture between the last step and this one, which is shown before the one that
   Port_Ps3VideoBeginRsx gave; it has to be drawn, or given back (NULL). 0: there is none this time. */
int Port_Ps3VideoBetween(uint32_t *offset) {
    uint32_t left;

    if (offset == NULL) {
        sBetween = -1;
        gVideoAlone[3]++;
        return 0;
    }
    if (!sFps60 || !sSteady || (sSentAt < sAloneTo && sCaptureFrom <= 0)) { /* (the captures make every step a late one) */
        gVideoAlone[sSteady]++;
        return 0;
    }
    /* A step that comes late moves all that follow by a blank. If this picture would be ready even before the last one
       of those that go before it is shown, with some time to spare, this step goes without and all are a blank earlier:
       but only once that has been so for a while, as where the steps vary the next late one would only move them back. */
    left = video_flips_left();
    if (left != 0 && sCaptureFrom <= 0) {
        int64_t blank = 16683, since = (int64_t)(sysGetSystemTime() - gcmGetLastFlipTime()) % blank;
        int64_t spare = left * blank - since - sRestUs;

        if (spare > 4000) {
            if (++sSpare >= SPARE_STEPS || spare > 4000 + blank) { /* (or there are two to win) */
                sSpare = 0;
                gVideoAlone[2]++;
                return 0;
            }
        } else {
            sSpare = 0;
        }
    }
    sBetween = video_free(sRsxBack);
    *offset = sDisplayOffset[sBetween];
    return 1;
}

/* test_fps_log: the rate the RSX present path puts pictures on screen at, averaged over 60 flips. */
static void video_fps_report(void) {
    static uint64_t tbFreq, lastTb;
    static unsigned frames;
    uint64_t now;

    if (sFpsLog < 0) {
        extern int Port_Setting(const char *name, int def);

        sFpsLog = Port_Setting("test_fps_log", 0);
    }
    if (!sFpsLog) {
        return;
    }
    if (tbFreq == 0) {
        tbFreq = sysGetTimebaseFrequency();
        lastTb = video_timebase();
    }
    now = video_timebase();
    frames++;
    if ((frames % 60) == 0) {
        if (now > lastTb && tbFreq != 0) {
            double ms = (double)(now - lastTb) * 1000.0 / (double)tbFreq;

            fprintf(stderr, "bt3: FPS presents=%u window=%.1fms rate=%.1f\n", frames, ms, 60000.0 / ms);
            if (video_perf_log_on() && sCmdFirst != NULL && sContext != NULL) {
                fprintf(stderr, "bt3: RING used=%u maxframe=%u bytes\n",
                        (unsigned)((sContext->current - sCmdFirst) * 4), sRingMaxFrameBytes);
            }
            fflush(stderr);
        }
        lastTb = now;
    }
}

/* Flips the buffer returned by Port_Ps3VideoBeginRsx. */
void Port_Ps3VideoEndRsx(void) {
    if (sContext == NULL) {
        return;
    }
    video_trace("rsx present flip");
    (void)video_flip(sRsxBack);
    Port_TimelineMark("submit");
    video_fps_report();
}

/* test_exit_after / test_capture_every: the emulator harness hooks. Both present paths tick once per
   frame they put on screen, then dump whatever pictures they have. */
int Port_Ps3VideoTestWantsFrame(void) {
    extern int gRsx3dPair; /* gs_rsx3d.c */

    sPresentCount++;
    if (sExitAfter < 0) {
        extern int Port_Setting(const char *name, int def);
        sExitAfter = Port_Setting("test_exit_after", 0);
    }
    if (sExitAfter > 0 && sPresentCount >= sExitAfter) {
        video_logf("vid: test exit after %d presents", sExitAfter);
        sSystemExit = 1;
        Port_Ps3VideoPoll();
    }
    if (sCaptureEvery < 0) {
        extern int Port_Setting(const char *name, int def);
        sCaptureEvery = Port_Setting("test_capture_every", 0);
    }
    if (sCaptureFrom < 0) {
        extern int Port_Setting(const char *name, int def);
        sCaptureFrom = Port_Setting("test_capture_from", 0);
    }
    if (gRsx3dPair != 0 || (sCaptureEvery > 0 && sPresentCount >= sCaptureFrom && (sPresentCount % (uint32_t)sCaptureEvery) == 0)) {
        sCaptureNext = 1;
    }
    if (!sCaptureNext) {
        return 0;
    }
    sCaptureNext = 0;
    return 1;
}

/* pixels: the picture's XRGB words (red in the low byte), stride_px in pixels. tag appends to the file
   name, so one frame can dump several views ("", "s", ...). */
void Port_Ps3VideoTestDump(const char *tag, const uint32_t *pixels, uint32_t width, uint32_t height,
                           uint32_t stride_px) {
    char name[32];

    snprintf(name, sizeof(name), "frame_%03d%s.bmp", sDumpCount, tag != NULL ? tag : "");
    if (!video_bmp(Port_WritePath(name), pixels, width, height, stride_px)) {
        return;
    }
    fprintf(stderr, "bt3-ps3: BMPDUMP %d%s present=%d %ux%u\n", sDumpCount, tag != NULL ? tag : "",
            sPresentCount, (unsigned)width, (unsigned)height);
    fflush(stderr);
    sDumpCount++;
}

/* The picture the game hands us is 512 x 448 (non-square GS pixels). Scale it to the picture rectangle of the
   screen (16:9 on PS3 by default, see Port_AspectMilli), nearest neighbour, into the back display buffer. The
   bars are cleared once at init and the blit never touches them again. */
void Port_Ps3VideoPresent(const uint32_t *xrgb, uint32_t width, uint32_t height) {
    static int sLoggedPresent;
    uint8_t back;
    uint32_t dw, dh, x0, y0, x, y;
    uint32_t stepX, stepY, sx, sy;
    uint32_t *dst;
    uint64_t tEnter;

    if (sContext == NULL) return;
    Port_Ps3VideoPoll();
    if (xrgb == NULL || width == 0 || height == 0) return;
    video_trace("software present enter");
    tEnter = video_timebase();
    if (sPrevPresentEndTb != 0 && tEnter > sPrevPresentEndTb) {
        sOutsideTb += tEnter - sPrevPresentEndTb;
    }
    if (Port_Ps3VideoTestWantsFrame()) {
        Port_Ps3VideoTestDump("", xrgb, width, height, width);
    }
    if (!sLoggedPresent) {
        uint64_t sum = 0;
        size_t n = (size_t)width * height, i;
        for (i = 0; i < n; i += 97) {
            sum += xrgb[i];
        }
        fprintf(stderr, "bt3-ps3: first GS frame submitted to RSX (%ux%u, sample sum %llu)\n",
                (unsigned)width, (unsigned)height, (unsigned long long)sum);
        sLoggedPresent = 1;
    }

    video_choose_back(&back);
    /* The picture's shape from plat_stub.c's widescreen mode: 4:3, true widescreen (16:9 by default) or stretched
       widescreen. Bars appear only when the screen is narrower than the picture. */
    video_picture_rect(&x0, &y0, &dw, &dh);

    if (!video_blit_frame(xrgb, width, height, back, dw, dh, x0, y0)) {
        /* Fixed-point nearest-neighbour steps keep the inner loop free of divides. */
        stepX = (uint32_t)(((uint64_t)width << 16) / dw);
        stepY = (uint32_t)(((uint64_t)height << 16) / dh);
        dst = sDisplay[back] + (size_t)y0 * (sPitch / 4) + x0;
        sy = 0;
        for (y = 0; y < dh; y++) {
            const uint32_t *src = xrgb + (size_t)(sy >> 16) * width;
            uint32_t *row = dst + (size_t)y * (sPitch / 4);

            sx = 0;
            for (x = 0; x < dw; x++) {
                row[x] = src[sx >> 16];
                sx += stepX;
            }
            sy += stepY;
        }
    }

    video_trace("software present blit done");
    if (video_flip(back) != 0) {
        video_trace("software present flip failed");
        return;
    }
    video_trace("software present flip done");

    /* test_fps_log: the chain counter in the GS code counts chains, not flips. This reports the rate the
       display actually updates at, averaged over 60 flips. */
    if (sFpsLog < 0) {
        extern int Port_Setting(const char *name, int def);
        sFpsLog = Port_Setting("test_fps_log", 0);
    }
    if (sFpsLog) {
        static uint64_t tbFreq, lastTb;
        static unsigned frames;
        uint64_t now;

        if (tbFreq == 0) {
            tbFreq = sysGetTimebaseFrequency();
            lastTb = video_timebase();
        }
        now = video_timebase();
        if (now > tEnter) {
            sPresentTb += now - tEnter;
        }
        sPrevPresentEndTb = now;
        frames++;
        if ((frames % 60) == 0) {
            if (now > lastTb && tbFreq != 0) {
                double ms = (double)(now - lastTb) * 1000.0 / (double)tbFreq;

                fprintf(stderr, "bt3: FPS presents=%u window=%.1fms rate=%.1f flipwait=%.1fms outside=%.1fms present=%.1fms\n",
                        frames, ms, 60000.0 / ms,
                        (double)sFlipWaitTb * 1000.0 / (double)tbFreq,
                        (double)sOutsideTb * 1000.0 / (double)tbFreq,
                        (double)sPresentTb * 1000.0 / (double)tbFreq);
                fflush(stderr);
            }
            lastTb = now;
            sFlipWaitTb = sOutsideTb = sPresentTb = 0;
        }
    }
}
