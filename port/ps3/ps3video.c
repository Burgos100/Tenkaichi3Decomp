/*
 * CPU-to-RSX scanout for the software GS path.
 *
 * The game still produces an XRGB frame in the GS reference renderer. This module scales
 * that 512 x 448 picture to the 4:3 rectangle of the display buffer and flips it with
 * VSync. Scaling on the PPU costs ~3 ms a frame; an RSX blit was tried, but the display
 * engine cannot read a plain main-memory buffer without an explicit mapping, so the
 * simple path stays until the buffer is copied into RSX-local memory first.
 */
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <rsx/rsx.h>
#include <sysmodule/sysmodule.h>
#include <sysutil/video.h>

/* The RSX command ring lives in PPU memory, but newlib's heap on this port is the small BSS arena of
   ps3memory.c, so a 16 MB memalign() there would fail. Keep it in BSS, where the size costs nothing at
   run time beyond the pages the RSX actually touches. */
#define RSX_IO_SIZE (8u * 1024u * 1024u)
#define RSX_CMD_SIZE (1024u * 1024u)

static gcmContextData *sContext;
static uint8_t sIoBuffer[RSX_IO_SIZE] __attribute__((aligned(1024u * 1024u)));
static uint32_t *sDisplay[2];
static uint32_t sWidth, sHeight, sPitch;
static uint8_t sFront;
static uint8_t sFlipPending;
static int sCaptureNext;
static int sCaptureEvery = -1; /* test_capture_every: dump one frame every N presents (0 = off) */

void Port_Ps3VideoCaptureNext(void) {
    sCaptureNext = 1;
}

int Port_Ps3VideoInit(void) {
    videoState state;
    videoResolution resolution;
    videoConfiguration config;
    uint32_t offset;
    unsigned i;

    if (sysModuleLoad(SYSMODULE_SYSUTIL) != SYSMODULE_OK &&
        sysModuleIsLoaded(SYSMODULE_SYSUTIL) != SYSMODULE_LOADED) {
        fprintf(stderr, "bt3-ps3: could not load system utility module\n");
        return -1;
    }
    if (sysModuleLoad(SYSMODULE_GCM_SYS) != SYSMODULE_OK &&
        sysModuleIsLoaded(SYSMODULE_GCM_SYS) != SYSMODULE_LOADED) {
        fprintf(stderr, "bt3-ps3: could not load GCM system module\n");
        return -1;
    }
    memset(&state, 0, sizeof(state));
    if (videoGetState(VIDEO_PRIMARY, 0, &state) != 0 || state.state != VIDEO_STATE_ENABLED ||
        videoGetResolution(state.displayMode.resolution, &resolution) != 0 ||
        resolution.width == 0 || resolution.height == 0) {
        fprintf(stderr, "bt3-ps3: active video query failed; trying 720p fallback\n");
        state.displayMode.resolution = VIDEO_RESOLUTION_720;
        if (videoGetResolution(state.displayMode.resolution, &resolution) != 0 ||
            resolution.width == 0 || resolution.height == 0) {
            state.displayMode.resolution = VIDEO_RESOLUTION_480;
            if (videoGetResolution(state.displayMode.resolution, &resolution) != 0 ||
                resolution.width == 0 || resolution.height == 0) {
                fprintf(stderr, "bt3-ps3: no usable video resolution\n");
                return -1;
            }
        }
    }
    sWidth = resolution.width;
    sHeight = resolution.height;
    sPitch = sWidth * 4;
    fprintf(stderr, "bt3-ps3: video %ux%u (mode %d)\n", sWidth, sHeight, (int)state.displayMode.resolution);

    /* The working PSL1GHT baseline brings RSX up before it configures the video mode. */
    if (rsxInit(&sContext, RSX_CMD_SIZE, RSX_IO_SIZE, sIoBuffer) != 0) {
        fprintf(stderr, "bt3-ps3: rsxInit failed (io buffer %p)\n", (void *)sIoBuffer);
        return -1;
    }
    memset(&config, 0, sizeof(config));
    config.resolution = state.displayMode.resolution;
    config.format = VIDEO_BUFFER_FORMAT_XRGB;
    config.aspect = VIDEO_ASPECT_AUTO;
    config.pitch = sPitch;
    if (videoConfigure(0, &config, NULL, 0) != 0) {
        fprintf(stderr, "bt3-ps3: could not configure the active video mode\n");
        return -1;
    }
    for (i = 0; i < 2; i++) {
        sDisplay[i] = (uint32_t *)rsxMemalign(64, sPitch * sHeight);
        if (sDisplay[i] == NULL || rsxAddressToOffset(sDisplay[i], &offset) != 0 ||
            gcmSetDisplayBuffer((uint8_t)i, offset, sPitch, sWidth, sHeight) != 0) {
            fprintf(stderr, "bt3-ps3: RSX display-buffer setup failed\n");
            return -1;
        }
        memset(sDisplay[i], 0, sPitch * sHeight);
    }
    sFront = 0;
    sFlipPending = 0;
    gcmSetFlipMode(GCM_FLIP_VSYNC);
    gcmResetFlipStatus();
    if (gcmSetFlip(sContext, 0) != 0) {
        fprintf(stderr, "bt3-ps3: initial RSX flip failed\n");
        return -1;
    }
    rsxFlushBuffer(sContext);
    gcmSetWaitFlip(sContext);
    return 0;
}

/* The picture the game hands us is 512 x 448 (a 4:3 image with non-square pixels). Scale it to the
   largest 4:3 rectangle of the screen, nearest neighbour, into the back display buffer. The bars are
   cleared once at init and the blit never touches them again. */
void Port_Ps3VideoPresent(const uint32_t *xrgb, uint32_t width, uint32_t height) {
    static int sLoggedPresent;
    static int sDumpCount;
    static int sPresentCount;
    uint8_t back;
    uint32_t dw, dh, x0, y0, x, y;
    uint32_t stepX, stepY, sx, sy;
    uint32_t *dst;

    if (sContext == NULL) return;
    if (xrgb == NULL || width == 0 || height == 0) return;
    sPresentCount++;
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

    /* 4:3 fit, letterboxed/pillarboxed in black. */
    dh = sHeight;
    dw = sHeight * 4 / 3;
    if (dw > sWidth) {
        dw = sWidth;
        dh = sWidth * 3 / 4;
    }
    x0 = (sWidth - dw) / 2;
    y0 = (sHeight - dh) / 2;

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

    if (gcmSetFlip(sContext, back) != 0) {
        return;
    }
    rsxFlushBuffer(sContext);
    gcmSetWaitFlip(sContext);
    sFlipPending = 1;
    sFront = back;
}
