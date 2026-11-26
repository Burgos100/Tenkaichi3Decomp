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
#include <unistd.h>
#include <rsx/rsx.h>
#include <rsx/mm.h>
#include <sys/memory.h>
#include <sys/systime.h>
#include <sysmodule/sysmodule.h>
#include <sysutil/sysutil.h>
#include <sysutil/video.h>

/* The RSX sees main memory through the LV2 page tables, and it needs the buffer's pages mapped by
   sys_mmapper with 1 MB pages and ANY access rights. That is what PSL1GHT's own newlib heap uses, but
   this port replaced newlib's sbrk with a BSS arena (ps3memory.c), so the buffers that the RSX reads
   are mapped here directly instead of sitting in the ELF's .bss (64 KB pages, PPU access only). The
   BSS copies stay as the fallback for a host that cannot map LV2 memory. */
#define RSX_IO_SIZE (8u * 1024u * 1024u)
#define RSX_CMD_SIZE (1024u * 1024u)

static gcmContextData *sContext;
static uint8_t sIoBufferBss[RSX_IO_SIZE] __attribute__((aligned(1024u * 1024u)));
static void *sIoBuffer;
static uint32_t *sDisplay[2];
static uint32_t sDisplayOffset[2];
static uint32_t sWidth, sHeight, sPitch;
static uint8_t sFront;
static uint8_t sFlipPending;
static int sCaptureNext;
static int sCaptureEvery = -1; /* test_capture_every: dump one frame every N presents (0 = off) */

/* The RSX blit engine can scale a picture from main memory into a display buffer, which is much cheaper
   than the PPU loop below (that loop writes every destination pixel through the RSX mapping). Its source
   must be a 1 MB-aligned main-memory block, so the frame is copied here first. present_blit=0 forces the
   PPU path. */
#define VIDEO_SCALE_BUF_SIZE (1024u * 1024u)
static uint32_t sScaleBufBss[VIDEO_SCALE_BUF_SIZE / 4] __attribute__((aligned(VIDEO_SCALE_BUF_SIZE)));
static void *sScaleBuf;
static uint32_t sScaleOffset;
static int sScaleMapped; /* 0: not tried, 1: mapped, -1: unavailable */
static int sPresentBlit = -1;
static int sFpsLog = -1; /* test_fps_log: report the real presented-frame rate */

/* The processor timebase: cheap enough to read every frame, and the same clock the PROF counters use. */
static uint64_t video_timebase(void) {
    uint32_t hi, lo;

    __asm__ __volatile__("mftbu %0; mftb %1" : "=r"(hi), "=r"(lo));
    return ((uint64_t)hi << 32) | lo;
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
           queuing a flip and waiting on it. Let the GPU finish, then put the FIFO to rest. */
        rsxSetWaitForIdle(sContext);
        gcmSetWaitFlip(sContext);
        rsxFinish(sContext, 1);
        video_logf("vid: RSX stopped for exit");
        sContext = NULL;
    }
}

/* Called every game blank and every present: the system menu's Quit Game must be answered by the app. */
void Port_Ps3VideoPoll(void) {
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
   mapping; the caller then falls back to its .bss copy. */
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

/* video_mode=1..4 in bt3_settings.txt starts with 720p, 1080p, 480p or 576p instead of the boot mode. */
static uint8_t video_setting_mode(void) {
    extern int Port_Setting(const char *name, int def);

    switch (Port_Setting("video_mode", 0)) {
    case 1: return VIDEO_RESOLUTION_720;
    case 2: return VIDEO_RESOLUTION_1080;
    case 3: return VIDEO_RESOLUTION_480;
    case 4: return VIDEO_RESOLUTION_576;
    default: return VIDEO_RESOLUTION_UNDEFINED;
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
    for (i = 0; i < 2; i++) {
        sDisplay[i] = (uint32_t *)rsxMemalign(64, (size_t)pitch * height);
        if (sDisplay[i] == NULL || rsxAddressToOffset(sDisplay[i], &offset) != 0 ||
            gcmSetDisplayBuffer((uint8_t)i, offset, pitch, width, height) != 0) {
            video_logf("vid: display buffer %u setup failed", i);
            ok = 0;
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
        gcmSetWaitFlip(sContext);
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
        sIoBuffer = sIoBufferBss;
        video_logf("vid: io buffer on .bss 0x%x", (unsigned)(uintptr_t)sIoBuffer);
    } else {
        video_logf("vid: io buffer LV2 mapped at 0x%x", (unsigned)(uintptr_t)sIoBuffer);
    }
    sScaleBuf = video_lv2_alloc(VIDEO_SCALE_BUF_SIZE, "scale");
    if (sScaleBuf == NULL) {
        sScaleBuf = sScaleBufBss;
        video_logf("vid: scale buffer on .bss 0x%x", (unsigned)(uintptr_t)sScaleBuf);
    } else {
        video_logf("vid: scale buffer LV2 mapped at 0x%x", (unsigned)(uintptr_t)sScaleBuf);
    }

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
    {
        extern int Port_AspectMilli(void);
        extern int Port_Widescreen(void);
        video_logf("vid: picture aspect=%d/1000 (widescreen=%d)", Port_AspectMilli(),
                   Port_Widescreen());
    }
    atexit(video_shutdown);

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
    if (sScaleMapped == 0) {
        if (gcmMapMainMemory(sScaleBuf, VIDEO_SCALE_BUF_SIZE, &sScaleOffset) != 0) {
            sScaleMapped = -1;
            video_logf("vid: scale blit unavailable (map failed); using the PPU scaler");
            return 0;
        }
        sScaleMapped = 1;
        video_logf("vid: scale blit on (source offset 0x%x)", (unsigned)sScaleOffset);
    }
    if (sScaleMapped < 0) {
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
    scale.interp = GCM_TRANSFER_INTERPOLATOR_NEAREST;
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

/* The picture the game hands us is 512 x 448 (non-square GS pixels). Scale it to the picture rectangle of the
   screen (16:9 on PS3 by default, see Port_AspectMilli), nearest neighbour, into the back display buffer. The
   bars are cleared once at init and the blit never touches them again. */
void Port_Ps3VideoPresent(const uint32_t *xrgb, uint32_t width, uint32_t height) {
    static int sLoggedPresent;
    static int sDumpCount;
    static int sPresentCount;
    static int sExitAfter = -1;
    uint8_t back;
    uint32_t dw, dh, x0, y0, x, y;
    uint32_t stepX, stepY, sx, sy;
    uint32_t *dst;

    if (sContext == NULL) return;
    Port_Ps3VideoPoll();
    if (xrgb == NULL || width == 0 || height == 0) return;
    sPresentCount++;
    if (sExitAfter < 0) { /* test_exit_after: exercise the exit path in an emulator (0 = off) */
        extern int Port_Setting(const char *name, int def);
        sExitAfter = Port_Setting("test_exit_after", 0);
    }
    if (sExitAfter > 0 && sPresentCount >= sExitAfter) {
        video_logf("vid: test exit after %d presents", sExitAfter);
        exit(0);
    }
    if (sCaptureEvery < 0) {
        extern int Port_Setting(const char *name, int def);
        sCaptureEvery = Port_Setting("test_capture_every", 0);
    }
    if (sCaptureEvery > 0 && (sPresentCount % (uint32_t)sCaptureEvery) == 0) {
        sCaptureNext = 1;
    }
    /* Capture only when the test harness asks for it: an automatic dump of every frame costs more than the
       rest of the frame on RPCS3 (0.65 MB of file I/O and a full-frame checksum). */
    if (sCaptureNext) {
        sCaptureNext = 0;
        char path[128];
        FILE *f;
        uint32_t stride = (width * 3 + 3) & ~3u;
        uint32_t data = stride * height;
        uint8_t hdr[54];
        sprintf(path, "/dev_hdd0/game/BT3P00001/USRDIR/frame_%03d.bmp", sDumpCount);
        f = fopen(path, "wb");
        if (f != NULL) {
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
                    const uint32_t *src = xrgb + (size_t)(height - 1 - by) * width;
                    uint8_t row[2048];

                    memset(row, 0, stride);
                    for (x = 0; x < width; x++) {
                        uint32_t c = src[x];

                        /* The frame's words are the GS's (red in the low byte), while a BMP stores blue,
                           green, red: write the low byte first or every dump comes out red/blue swapped. */
                        row[x * 3 + 0] = (uint8_t)c;
                        row[x * 3 + 1] = (uint8_t)(c >> 8);
                        row[x * 3 + 2] = (uint8_t)(c >> 16);
                    }
                    fwrite(row, 1, stride, f);
                }
            }
            fclose(f);
            fprintf(stderr, "bt3-ps3: BMPDUMP %d present=%d %ux%u\n", sDumpCount, sPresentCount,
                    (unsigned)width, (unsigned)height);
            fflush(stderr);
            sDumpCount++;
        }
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

    /* Wait on the PPU for the previous flip before touching the buffers again, so a slow frame cannot
       overwrite a picture the RSX is still putting on screen. */
    if (sFlipPending) {
        while (gcmGetFlipStatus() != 0) {
            usleep(200);
        }
        gcmResetFlipStatus();
        sFlipPending = 0;
    }

    back = (uint8_t)(sFront ^ 1);

    /* The picture's shape from plat_stub.c's widescreen mode: 4:3, true widescreen (16:9 by default) or stretched
       widescreen. Bars appear only when the screen is narrower than the picture. */
    {
        extern int Port_AspectMilli(void);
        uint32_t aspect = (uint32_t)Port_AspectMilli();

        dh = sHeight;
        dw = (uint32_t)(((uint64_t)sHeight * aspect) / 1000u);
        if (dw > sWidth) {
            dw = sWidth;
            dh = (uint32_t)(((uint64_t)sWidth * 1000u) / aspect);
        }
    }
    x0 = (sWidth - dw) / 2;
    y0 = (sHeight - dh) / 2;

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

    if (gcmSetFlip(sContext, back) != 0) {
        return;
    }
    rsxFlushBuffer(sContext);
    gcmSetWaitFlip(sContext);
    sFlipPending = 1;
    sFront = back;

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
        frames++;
        if ((frames % 60) == 0) {
            now = video_timebase();
            if (now > lastTb && tbFreq != 0) {
                double ms = (double)(now - lastTb) * 1000.0 / (double)tbFreq;

                fprintf(stderr, "bt3: FPS presents=%u window=%.1fms rate=%.1f\n", frames, ms, 60000.0 / ms);
                fflush(stderr);
            }
            lastTb = now;
        }
    }
}
