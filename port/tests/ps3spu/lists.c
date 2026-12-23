/*
 * Display lists of a real fight (capture.sh) drawn again by the PS3 build's own objects (gs_core, gs_vu1, gs_rsx3d,
 * librsx), big-endian under qemu, into an RSX that is only memory. draw.sh links it with port/tests/ps3fight's
 * linux.c, which is the rest of the console, and runs it.
 *   program <work folder> <the disc's folder> <file.list>...
 * Each list is drawn four times: the textures and the meshes are made in the first ones. The last is between trace_on()
 * and trace_off(), for instructions.py to count, and its commands are left in <file.list>.rsx.
 */
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* linux.c is the RSX, but for the end of a picture: its commands stay to be written to the file */
extern void *Port_Ps3VideoContext(void); /* four pointers of 32 bits: begin, end, current, callback */
static uint32_t *sCommands, sCommandBytes;
void Port_Ps3VideoEndRsx(void) {
    uint32_t *context = Port_Ps3VideoContext();
    sCommands = (uint32_t *)(uintptr_t)context[0];
    sCommandBytes = context[2] - context[0];
    context[2] = context[0];
}

__attribute__((noinline)) void trace_on(void) { __asm__ volatile(""); }
__attribute__((noinline)) void trace_off(void) { __asm__ volatile(""); }

/* A captured list: its pages, together where they were together, at addresses of now. */
static uint32_t sPageAt[1 << 20];
static uint32_t moved(uint32_t a) { return sPageAt[a >> 12] | (a & 4095); }

extern int gGsMainFbp; /* gs_sony.c */

static uint32_t load(const char *path, int *tte) {
    FILE *f = fopen(path, "rb");
    uint32_t head[5], *pages, i, extra = 0, at, tadr, stack[2], sp = 0, guard;
    uint8_t *mem, *seen;

    if (f == NULL || fread(head, 4, 5, f) != 5 || head[0] != 0x4254334Cu) {
        fprintf(stderr, "lists: %s is not a list\n", path);
        exit(1);
    }
    pages = malloc(head[3] * 4);
    fread(pages, 4, head[3], f);
    for (i = 1; i < head[3]; i++) {
        extra += pages[i] != pages[i - 1] + 4096;
    }
    mem = memalign(1 << 20, (head[3] + extra + 1) * 4096);
    for (i = 0; i < head[3]; i++) {
        mem += i != 0 && pages[i] != pages[i - 1] + 4096 ? 4096 : 0;
        sPageAt[pages[i] >> 12] = (uint32_t)(uintptr_t)mem;
        fread(mem, 4096, 1, f);
        mem += 4096;
    }
    fclose(f);
    seen = calloc(1 << 25, 1); /* a bit for each 16 bytes: a chain that is called twice is moved once */
    for (guard = 0, at = head[1]; guard < 100000; guard++) {
        uint32_t *tag = (uint32_t *)(uintptr_t)moved(at), qwc = tag[0] & 0xFFFF, id = (tag[0] >> 28) & 7, ref = tag[1];
        static uint32_t old[1 << 16][2]; /* what a moved tag said */
        uint32_t slot = (at >> 4) & 0xFFFF;
        int again = (seen[at >> 7] >> ((at >> 4) & 7)) & 1;

        if (again) {
            while (old[slot][0] != at) {
                slot = (slot + 1) & 0xFFFF;
            }
            ref = old[slot][1];
        } else {
            while (old[slot][0] != 0) {
                slot = (slot + 1) & 0xFFFF;
            }
            old[slot][0] = at;
            old[slot][1] = ref;
            seen[at >> 7] |= 1 << ((at >> 4) & 7);
            if (id == 0 || (id >= 2 && id <= 5)) {
                tag[1] = moved(ref);
            }
        }
        if (id == 0 || id == 7 || (id == 6 && sp == 0)) {
            break;
        }
        if (id == 5 && sp < 2) {
            stack[sp++] = at + 16 + qwc * 16;
        }
        at = id == 1 ? at + 16 + qwc * 16 : id == 2 || id == 5 ? ref : id == 6 ? stack[--sp] : at + 16;
    }
    tadr = moved(head[1]);
    *tte = (int)head[2];
    gGsMainFbp = (int)head[4];
    free(pages);
    free(seen);
    return tadr;
}

extern void Port_GsVif1Chain(uint32_t tadr, int tte);
extern int GsGpu_Init(void);
extern int gsSkipFrame; /* ps3compat.c */

int __wrap_main(int argc, char **argv) {
    int i, k, tte;

    if (!GsGpu_Init()) {
        fprintf(stderr, "lists: no renderer\n");
        return 1;
    }
    for (i = 3; i < argc; i++) {
        uint32_t tadr = load(argv[i], &tte);
        char path[512];
        FILE *f;

        gsSkipFrame = i == 3; /* the first frame is the software's: not drawn */
        for (k = i == 3 ? -1 : 0; k < 4; k++) {
            if (k == 3) { trace_on(); }
            Port_GsVif1Chain(tadr, tte);
            if (k == 3) { trace_off(); }
            gsSkipFrame = 0;
        }
        snprintf(path, sizeof(path), "%s.rsx", argv[i]);
        f = fopen(path, "wb");
        fwrite(sCommands, 1, sCommandBytes, f);
        fclose(f);
        fprintf(stderr, "lists: %s: %u bytes of commands\n", argv[i], sCommandBytes);
    }
    return 0;
}
