/* Between the mixer (ps3mix.c, also run on a PC by port/tests/ps3snd) and the console's side of it (ps3audio.c). */
#ifndef PS3AUDIO_H
#define PS3AUDIO_H
#include <stdint.h>

#define PORT_MIX_FRAMES 256 /* one block of the console's audio port */

void Port_MixBlock(float *out); /* the next block: stereo, 48 kHz, -1..1 */

int Port_AudioStart(void); /* opens the port and starts the threads; 0 = no sound */
void Port_AudioLock(void); /* recursive: between the game's thread and the mixer's */
void Port_AudioUnlock(void);

/* A file read in the background, by the one thread that uses the disc while the game plays: buf holds the first got
   bytes of size, more as they arrive; what cannot be read is zero. Nothing of it waits for the disc. Start takes a
   sound's file into memory of its own, Into some bytes of a file into the game's; after Drop, also in the middle of the
   reading, neither is written any more and the first is freed. Game thread only. */
typedef struct PortLoad {
    uint8_t *buf;
    uint32_t size;
    volatile uint32_t got;
    volatile int state; /* ps3audio.c */
    int into, failed;
    uint32_t base;
    char path[256];
} PortLoad;
PortLoad *Port_LoadStart(const char *path);
PortLoad *Port_LoadInto(const char *host, uint32_t base, uint32_t size, void *buf); /* NULL: read it yourself */
int Port_LoadDone(const PortLoad *load); /* all of it is there */
void Port_LoadNap(void);                 /* a moment for whoever waits for one all the same */
void Port_LoadDrop(PortLoad *load);

#endif
