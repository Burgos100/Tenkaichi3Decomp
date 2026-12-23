/*
 * Added to port/tests/ps3fight's program by capture.sh: keeps some of the display lists of the fight as files, the
 * memory pages they are made of and where they were, for lists.c to draw again. They hold the disc's models and
 * textures: never in the repository.
 *   CAPTURE=<folder>   CAPTURE_AT=<list>,<list>...: which, counted from the start of the fight; two in a row of each
 *   SPLIT=1            the screen in two
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern char **environ;
extern uint32_t gBtlSeq; /* the game's */
extern int BtlSeq_GetState(void);
extern int gGsMainFbp;   /* gs_sony.c: the buffer the picture is drawn into */
extern void __real_Port_GsVif1Chain(uint32_t tadr, int tte);
extern const void *Port_Ptr(uint32_t addr);

static const char *option(const char *name) { /* getenv is the program's own */
    char **e;
    for (e = environ; *e != NULL; e++) {
        if (strncmp(*e, name, strlen(name)) == 0 && (*e)[strlen(name)] == '=') {
            return *e + strlen(name) + 1;
        }
    }
    return NULL;
}

int __wrap_Port_TestScreen(void) { return option("SPLIT") != NULL ? 1 : -1; }

static uint8_t sPages[1 << 20]; /* of 4 KB, of the first 4 GB: 1, the list has something there */
static void touch(uint32_t at, uint32_t size) {
    uint32_t p;
    for (p = at >> 12; size != 0 && p <= (at + size - 1) >> 12; p++) {
        sPages[p] = 1;
    }
}

static uint32_t address(uint32_t a) { return a >= 0x10000000u && a < 0x20000000u ? a : (uint32_t)(uintptr_t)Port_Ptr(a); } /* gs_core.c gs_dma_ptr */

static void keep(const char *folder, unsigned n, uint32_t tadr, int tte) {
    uint32_t stack[2], sp = 0, guard, head[5] = {0x4254334Cu, tadr, (uint32_t)tte, 0, (uint32_t)gGsMainFbp}, at = tadr, p;
    char path[512];
    FILE *f;

    memset(sPages, 0, sizeof(sPages));
    for (guard = 0; guard < 100000; guard++) { /* gs_core.c walk_chain */
        const uint32_t *tag = (const uint32_t *)(uintptr_t)address(at);
        uint32_t qwc = tag[0] & 0xFFFF, id = (tag[0] >> 28) & 7, ref = tag[1];
        touch(address(at), 16);
        if (id == 0 || id == 3 || id == 4) {
            touch(address(ref), qwc * 16);
        } else {
            touch(address(at) + 16, qwc * 16);
        }
        if (id == 0 || id == 7 || (id == 6 && sp == 0)) {
            break;
        }
        if (id == 5 && sp < 2) {
            stack[sp++] = at + 16 + qwc * 16;
        }
        at = id == 1 ? at + 16 + qwc * 16 : id == 2 || id == 5 ? ref : id == 6 ? stack[--sp] : at + 16;
    }
    snprintf(path, sizeof(path), "%s/%05u.list", folder, n);
    f = fopen(path, "wb");
    if (f == NULL) {
        return;
    }
    for (p = 0; p < 1 << 20; p++) {
        head[3] += sPages[p];
    }
    fwrite(head, 4, 5, f);
    for (p = 0; p < 1 << 20; p++) {
        if (sPages[p]) {
            uint32_t page = p << 12;
            fwrite(&page, 4, 1, f);
        }
    }
    for (p = 0; p < 1 << 20; p++) {
        if (sPages[p]) {
            fwrite((const void *)(uintptr_t)(p << 12), 4096, 1, f);
        }
    }
    fclose(f);
    fprintf(stderr, "capture: list %u, %u tags, %u pages\n", n, guard + 1, head[3]);
}

void __wrap_Port_GsVif1Chain(uint32_t tadr, int tte) {
    static unsigned n;
    const char *folder = option("CAPTURE"), *at = option("CAPTURE_AT");

    if (folder != NULL && at != NULL && gBtlSeq != 0 && BtlSeq_GetState() == 3) {
        while (at != NULL && *at != '\0') {
            unsigned want = (unsigned)strtoul(at, (char **)&at, 10);
            if (n == want || n == want + 1) {
                keep(folder, n, tadr, tte);
            }
            at += *at == ',';
        }
        n++;
    }
    __real_Port_GsVif1Chain(tadr, tte);
}
