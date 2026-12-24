#ifndef BT3_PS3_VIDEO_H
#define BT3_PS3_VIDEO_H

#include <stdint.h>
#include <rsx/rsx.h>

int Port_Ps3VideoInit(void);
void Port_Ps3VideoPresent(const uint32_t *xrgb, uint32_t width, uint32_t height);
void Port_Ps3VideoPoll(void);

/* RSX 2D backend: the display context, the picture rectangle, and the back-buffer/flip pair. */
gcmContextData *Port_Ps3VideoContext(void);
void Port_Ps3VideoPictureRect(uint32_t *x, uint32_t *y, uint32_t *w, uint32_t *h);
int Port_Ps3VideoBeginRsx(uint32_t *offset, uint32_t *pitch, uint32_t *width, uint32_t *height,
                          uint32_t **pixels);
int Port_Ps3VideoFps60(int on);
int Port_Ps3VideoBetween(uint32_t *offset); /* fps60 */
#define VIDEO_SPARE_SIZE (1024u * 1024u)
uint32_t *Port_Ps3VideoSpare(uint32_t *offset);
void Port_Ps3VideoWaitFlip(void);
uint32_t Port_Ps3VideoFinish(void);
void Port_Ps3VideoEndRsx(void);
#define VIDEO_TILE_SCREENS 4 /* the first tiles are the display's buffers */
#define VIDEO_TILE_ALIGN 65536u
int Port_Ps3VideoTile(int index, uint32_t offset, uint32_t size, uint32_t pitch, int bank);
int Port_Ps3VideoTileScreens(int on);
void Port_Ps3VideoSection(int section); /* ps3parts.h SEC_*: what the commands from here on are for */

/* A linear texture in local memory (gs_rsx2d.c), for both RSX back ends. */
void Rsx_TextureDesc(gcmTexture *t, uint32_t offset, uint16_t w, uint16_t h, uint8_t format);

/* The harness hooks (test_exit_after / test_capture_every), shared by both present paths. */
int Port_Ps3VideoTestWantsFrame(void);
void Port_Ps3VideoTestDumpRsx(uint32_t offset, uint32_t pitch, uint32_t width, uint32_t height);
int Port_Ps3VideoPhoto(uint32_t offset, uint32_t pitch, uint32_t width, uint32_t height);
void Port_Ps3VideoTestDump(const char *tag, const uint32_t *pixels, uint32_t width, uint32_t height,
                           uint32_t stride_px);

#endif
