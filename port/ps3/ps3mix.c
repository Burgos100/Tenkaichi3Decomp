/*
 * PS3: the sound's mixer. The PC port's sound code (snd_adx.c: music and voices; snd_se.c: the effects) hands its
 * sound to SDL "streams"; this is that part of SDL, down to one block of 48 kHz stereo floats (Port_MixBlock) for the
 * thread in ps3audio.c. The approach and the filter's shape are those of the Vita port (vita_audio.c and
 * vita_resample.c of arielxflores/Tenkaichi3Decomp-Vita, AGPL-3.0).
 *
 * The effects come at 48 kHz and are added as they are. The ADX files are 16, 24 or 48 kHz (all 65,201 of the disc),
 * so a stream goes up by a whole factor: each output sample is made of the 32 input samples around it, weighted with
 * a windowed sinc, one row of weights per position between two input samples.
 *
 * Compiled for the FPU, as are the two sound files (halbuild.sh): no float may cross to the soft-float game code.
 */
#include <math.h>
#include <string.h>
#include <SDL3/SDL.h>
#include "ps3audio.h"

#define OUT_RATE 48000
#define STREAMS 17  /* snd_adx.c's 16 players and the effects */
#define FIFO 4096   /* frames: a block's need (288) and the most a callback adds beyond it (1920) */
#define TAPS 32
#define PAST (TAPS / 2 - 1) /* of them before the output sample's own moment */
#define MAX_UP 3

struct SDL_AudioStream {
    int used, bound, up;
    float gain;
    SDL_AudioStreamCallback cb;
    void *user;
    int count, phase;    /* frames in fifo; position between two input frames, 0..up-1 */
    float fifo[FIFO * 2]; /* (floats: the PPU converts slowly, so once per input sample) */
};

static struct SDL_AudioStream sStreams[STREAMS];
static float sCoef[MAX_UP + 1][MAX_UP][TAPS];

static double bessel_i0(double x) {
    double sum = 1.0, term = 1.0;
    int k;
    for (k = 1; k < 40; k++) {
        term *= x * x * 0.25 / ((double)k * (double)k);
        sum += term;
    }
    return sum;
}

static void make_filter(int up) {
    const double beta = 7.0, fc = 0.5 * 0.97; /* mirror images 70 dB down; the edge at 97% of the input's limit */
    int p, j;
    for (p = 0; p < up; p++) {
        double w[TAPS], sum = 0.0;
        for (j = 0; j < TAPS; j++) {
            double t = (double)(j - PAST) - (double)p / (double)up, u = t / (double)(TAPS / 2);
            double x = 2.0 * 3.14159265358979323846 * fc * t;
            w[j] = u <= -1.0 || u >= 1.0 ? 0.0 : (j == PAST && p == 0 ? 1.0 : sin(x) / x) * bessel_i0(beta * sqrt(1.0 - u * u));
            sum += w[j];
        }
        for (j = 0; j < TAPS; j++) {
            sCoef[up][p][j] = (float)(w[j] / sum);
        }
    }
}

/* Nothing played yet: silence before the first frame, so that it is heard at its moment. */
static void preroll(SDL_AudioStream *s) {
    s->phase = 0;
    s->count = s->up > 1 ? PAST : 0;
    memset(s->fifo, 0, sizeof(float) * 2 * PAST);
}

static void mix_stream(SDL_AudioStream *s, float *out) {
    const int up = s->up, taps = up > 1 ? TAPS : 1;
    const int need = (s->phase + PORT_MIX_FRAMES - 1) / up + taps;
    const float gain = s->gain / 32768.0f;
    const float *x = s->fifo;
    int i, j, pos = 0;

    if (s->count < need && s->cb != NULL) {
        s->cb(s->user, s, (need - s->count) * 4, need * 4);
    }
    if (s->count <= (up > 1 ? PAST : 0)) {
        return; /* nothing left but the past */
    }
    if (s->count < need) { /* its end, or data that is late */
        memset(&s->fifo[s->count * 2], 0, sizeof(float) * 2 * (size_t)(need - s->count));
    }
    if (up == 1) {
        for (i = 0; i < PORT_MIX_FRAMES * 2; i++) {
            out[i] += x[i] * gain;
        }
        pos = PORT_MIX_FRAMES;
    } else {
        /* shortcut: 64 scalar multiply-adds a sample, about 3% of the PPU with six players; AltiVec if it is felt */
        for (i = 0; i < PORT_MIX_FRAMES; i++) {
            const float *c = sCoef[up][s->phase];
            float l = 0.0f, r = 0.0f;
            for (j = 0; j < TAPS; j++) {
                l += x[(pos + j) * 2] * c[j];
                r += x[(pos + j) * 2 + 1] * c[j];
            }
            out[i * 2] += l * gain;
            out[i * 2 + 1] += r * gain;
            if (++s->phase == up) {
                s->phase = 0;
                pos++;
            }
        }
    }
    if (pos >= s->count) {
        preroll(s);
    } else {
        s->count -= pos;
        memmove(s->fifo, &s->fifo[pos * 2], sizeof(float) * 2 * (size_t)s->count);
    }
}

void Port_MixBlock(float *out) {
    int k, i;
    memset(out, 0, sizeof(float) * 2 * PORT_MIX_FRAMES);
    Port_AudioLock();
    for (k = 0; k < STREAMS; k++) {
        if (sStreams[k].used && sStreams[k].bound) {
            mix_stream(&sStreams[k], out);
        }
    }
    Port_AudioUnlock();
    for (i = 0; i < PORT_MIX_FRAMES * 2; i++) {
        out[i] = out[i] > 1.0f ? 1.0f : out[i] < -1.0f ? -1.0f : out[i];
    }
}

/* ------------------------------------------------------------------------------------ SDL's functions */

bool SDL_InitSubSystem(uint32_t flags) { (void)flags; return true; }
bool SDL_ResumeAudioDevice(SDL_AudioDeviceID dev) { (void)dev; return true; }
const char *SDL_GetCurrentAudioDriver(void) { return "PS3 audio port, 48 kHz"; }
const char *SDL_GetError(void) { return "PS3 audio"; }

SDL_AudioDeviceID SDL_OpenAudioDevice(SDL_AudioDeviceID id, const SDL_AudioSpec *spec) {
    int up;
    (void)id; (void)spec;
    for (up = 2; up <= MAX_UP; up++) {
        make_filter(up);
    }
    return Port_AudioStart() ? 1 : 0;
}

SDL_AudioStream *SDL_CreateAudioStream(const SDL_AudioSpec *src, const SDL_AudioSpec *dst) {
    SDL_AudioStream *s = NULL;
    int k;
    (void)dst;
    if (src->channels != 2 || src->freq <= 0 || OUT_RATE % src->freq != 0 || OUT_RATE / src->freq > MAX_UP) {
        return NULL;
    }
    Port_AudioLock();
    for (k = 0; k < STREAMS && s == NULL; k++) {
        if (!sStreams[k].used) {
            s = &sStreams[k];
            s->up = OUT_RATE / src->freq;
            s->gain = 1.0f;
            s->bound = 0;
            s->cb = NULL;
            preroll(s);
            s->used = 1;
        }
    }
    Port_AudioUnlock();
    return s;
}

bool SDL_SetAudioStreamGetCallback(SDL_AudioStream *s, SDL_AudioStreamCallback cb, void *userdata) {
    Port_AudioLock();
    s->user = userdata;
    s->cb = cb;
    Port_AudioUnlock();
    return true;
}

bool SDL_BindAudioStream(SDL_AudioDeviceID dev, SDL_AudioStream *s) {
    (void)dev;
    Port_AudioLock();
    s->bound = 1;
    Port_AudioUnlock();
    return true;
}

/* (from the stream's callback: the lock is held) */
bool SDL_PutAudioStreamData(SDL_AudioStream *s, const void *buf, int len) {
    const int16_t *p = buf;
    int frames = len / 4, i;
    if (frames > FIFO - s->count) {
        frames = FIFO - s->count;
    }
    for (i = 0; i < frames * 2; i++) {
        s->fifo[s->count * 2 + i] = (float)p[i];
    }
    s->count += frames;
    return true;
}

bool SDL_SetAudioStreamGain(SDL_AudioStream *s, float gain) { s->gain = gain; return true; }
bool SDL_LockAudioStream(SDL_AudioStream *s) { (void)s; Port_AudioLock(); return true; }
bool SDL_UnlockAudioStream(SDL_AudioStream *s) { (void)s; Port_AudioUnlock(); return true; }

bool SDL_ClearAudioStream(SDL_AudioStream *s) {
    Port_AudioLock();
    preroll(s);
    Port_AudioUnlock();
    return true;
}

void SDL_DestroyAudioStream(SDL_AudioStream *s) {
    Port_AudioLock();
    s->used = 0;
    Port_AudioUnlock();
}

/* ----------------------------------------- what the sound code asks of the parts this build leaves out:
   online play (net.c), the screen reader (a11y.c), mp3/wav/flac files (snd_ma.c). Real functions, not the link's
   placeholders: those print, and the mixer's thread must not. */
int Port_NetSession(void) { return 0; }
int Port_NetActive(void) { return 0; }
int Port_NetSpeedMilli(void) { return 1000; }
int Port_NetVoiceAlt(void) { return 0; }
unsigned Port_NetTick(void) { return 0; }
float PortA11y_StreamGain(const void *player) { (void)player; return 1.0f; }
void PortA11y_StreamStart(const char *path) { (void)path; }
int PortMa_Format(const char *path) { (void)path; return 0; }
int PortMa_Blanks(const char *path) { (void)path; return 0; }
void *PortMa_Start(const char *path, int loop) { (void)path; (void)loop; return NULL; }
void PortMa_Stop(void *handle) { (void)handle; }
void PortMa_SetPan(void *handle, int pan0, int pan1) { (void)handle; (void)pan0; (void)pan1; }
void PortMa_Pause(void *handle, int paused) { (void)handle; (void)paused; }
int PortMa_AtEnd(void *handle) { (void)handle; return 1; }
void PortMa_SetMono(int mono) { (void)mono; }
void PortMa_SetVolume(void *handle, float gain) { (void)handle; (void)gain; }
