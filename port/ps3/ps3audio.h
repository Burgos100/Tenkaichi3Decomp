/* Between the mixer (ps3mix.c, also run on a PC by port/tests/ps3snd) and the console's side of it (ps3audio.c). */
#ifndef PS3AUDIO_H
#define PS3AUDIO_H
#include <stdint.h>

#define PORT_MIX_FRAMES 256 /* one block of the console's audio port */

void Port_MixBlock(float *out); /* the next block: stereo, 48 kHz, -1..1 */

int Port_AudioStart(void); /* opens the port and starts the threads; 0 = no sound */
void Port_AudioLock(void); /* recursive: between the game's thread and the mixer's */
void Port_AudioUnlock(void);

/* A sound file read in the background: buf holds the first got bytes of size, more as they arrive. The header (2048
   bytes, or the whole file) is there on return. Drop frees it, also in the middle of the reading. Game thread only. */
typedef struct PortLoad {
    uint8_t *buf;
    uint32_t size;
    volatile uint32_t got;
    volatile int state; /* ps3audio.c */
    int32_t fd, failed;
} PortLoad;
PortLoad *Port_LoadStart(const char *path);
void Port_LoadDrop(PortLoad *load);

#endif
