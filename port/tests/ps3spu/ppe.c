/*
 * What the console's PPU would take to draw a list, with its caches: a library put under qemu-ppc64 (LD_PRELOAD, draw.sh
 * with PPE=1), which takes the registers that qemu prints before each instruction (-d cpu) before they become text.
 * instructions.py says what each instruction reads, writes and takes. Between lists.c's trace_on() and
 * trace_off(), an instruction starts when its unit and what it reads are ready, two in a cycle at the most, in order:
 *   first cache   32 KB, 4 ways, only of what is read; second, 512 KB, 8 ways; lines of 128 bytes; empty at the start,
 *                 since the game's own work was there meanwhile. 6 lines on their way from memory at the most
 *   stores        wait for their line in a queue of 16, and hold the program up only when it is full
 *   video memory  has no cache: each store goes there on its own
 *   a load of what was stored less than HELD cycles before waits for it; a jump that was not foreseen, for JUMP
 * The costs are the environment's (below, in cycles of 3.2 GHz); port/ps3/ps3bench.c measures them on a console.
 * It leaves out the other thread of the PPU, the translation of addresses and what the RSX makes it wait.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { LOAD = 1, STORE = 2, JUMP_IF = 4, JUMP_TO = 8, AHEAD = 16, ZERO = 32, ALL = 64 };
typedef struct {
    uint8_t unit, late, busy, kind, size, base, index, reads[6], writes[3];
    uint16_t function;
    int32_t offset;
} Op; /* instructions.py */
enum { WORK, MEMORY, SECOND, VIDEO, QUEUE, HELD, FORESIGHT, CODE, WHYS };
static const char *const kWhy[WHYS] = {"work", "memory", "2nd cache", "video", "stores", "store->load", "jumps", "code"};
enum { NONE = 255, REGS = 104 };

static Op *sOps;
static uint32_t sFirst, sOpCount, sOn, sOff;
static char (*sNames)[64];
static uint32_t sNameCount;
static uint64_t sCost[WHYS] = {0, 400, 40, 13, 0, 40, 23, 0}; /* PPE_COST="memory 2nd video store->load jumps" */
static uint32_t sVideoFrom = 0x40400000, sVideoTo = 0x60000000; /* linux.c rsxMemalign, after the commands' 4 MB */

static struct { uint64_t cycles[WHYS], count, lines, video, videoBytes; } *sBy;
static uint64_t sClock, sFree[4], sReady[REGS];
static uint8_t sWhy[REGS];
static int sPair;

typedef struct { uint32_t tag; uint64_t there, used; } Line;
static Line sL1[64][4], sL2[512][8], sCode[128][2];
static uint64_t sTick; /* the caches' last use */
static uint64_t sComing[6], sQueue[16];
static uint32_t sQueueAt, sQueueLine;
static uint64_t sVideoFree;
static struct { uint32_t at; uint64_t when; } sStored[1024];

static Line *find(Line *set, int ways, uint32_t line, int *hit) {
    int i, old = 0;
    for (i = 0; i < ways; i++) {
        if (set[i].tag == line) {
            *hit = 1;
            return &set[i];
        }
        if (set[i].used < set[old].used) {
            old = i;
        }
    }
    *hit = 0;
    return &set[old];
}

/* When the line is in the second cache, asked for at `at`. */
static uint64_t second(uint32_t line, uint64_t at, int function, int *why) {
    int hit, i, soon = 0;
    Line *l = find(sL2[line & 511], 8, line, &hit);
    if (!hit) {
        for (i = 1; i < 6; i++) {
            soon = sComing[i] < sComing[soon] ? i : soon;
        }
        at = at > sComing[soon] ? at : sComing[soon];
        l->tag = line;
        l->there = sComing[soon] = at + sCost[MEMORY];
        sBy[function].lines++;
    }
    l->used = ++sTick;
    *why = l->there > at ? MEMORY : SECOND;
    return l->there > at ? l->there : at;
}

static int most(const void *a, const void *b) {
    uint64_t x = 0, y = 0;
    int i;
    for (i = 0; i < WHYS; i++) {
        x += sBy[*(const uint32_t *)a].cycles[i], y += sBy[*(const uint32_t *)b].cycles[i];
    }
    return x < y ? 1 : x > y ? -1 : 0;
}

static void report(void) {
    uint32_t *order, i, k;
    FILE *out = sOps != NULL ? fopen(getenv("PPE_OUT"), "w") : NULL;
    uint64_t all[WHYS] = {0}, count = 0, lines = 0, video = 0, bytes = 0;

    if (out == NULL) {
        return;
    }
    order = calloc(sNameCount, 4);
    for (i = 0; i < sNameCount; i++) {
        order[i] = i;
        for (k = 0; k < WHYS; k++) {
            all[k] += sBy[i].cycles[k];
        }
        count += sBy[i].count, lines += sBy[i].lines, video += sBy[i].video, bytes += sBy[i].videoBytes;
    }
    qsort(order, sNameCount, 4, most);
    fprintf(out, "%.2f ms, %llu instructions, %llu lines from memory, %llu stores to video of %llu bytes\n     ms   instr.  lines  video", (double)sClock / 3.2e6,
            (unsigned long long)count, (unsigned long long)lines, (unsigned long long)video, (unsigned long long)bytes);
    for (k = 0; k < WHYS; k++) {
        fprintf(out, " %11s", kWhy[k]);
    }
    fprintf(out, "\n%7.2f %8llu %6llu %6llu", (double)sClock / 3.2e6, (unsigned long long)count, (unsigned long long)lines, (unsigned long long)video);
    for (k = 0; k < WHYS; k++) {
        fprintf(out, " %11.2f", (double)all[k] / 3.2e6);
    }
    fprintf(out, "  all\n");
    for (i = 0; i < sNameCount && sBy[order[i]].count != 0; i++) {
        uint64_t sum = 0;
        for (k = 0; k < WHYS; k++) {
            sum += sBy[order[i]].cycles[k];
        }
        fprintf(out, "%7.3f %8llu %6llu %6llu", (double)sum / 3.2e6, (unsigned long long)sBy[order[i]].count, (unsigned long long)sBy[order[i]].lines,
                (unsigned long long)sBy[order[i]].video);
        for (k = 0; k < WHYS; k++) {
            fprintf(out, " %11.3f", (double)sBy[order[i]].cycles[k] / 3.2e6);
        }
        fprintf(out, "  %s\n", sNames[order[i]]);
    }
    fclose(out);
}

static void step(uint32_t pc, const uint64_t *r) {
    static uint32_t before, history;
    static uint8_t guess[4096];
    static int on;
    const Op *o;
    uint64_t at, t, was = sClock;
    uint32_t a = 0, i;
    int hit, why = WORK, f;

    if (pc == sOn || pc == sOff) {
        if (on && pc == sOff) {
            report(); /* (qemu leaves without a word) */
        }
        on = pc == sOn;
        return;
    }
    if (!on || pc < sFirst || (pc - sFirst) / 4 >= sOpCount) {
        return;
    }
    o = &sOps[(pc - sFirst) / 4];
    f = o->function;
    at = sClock;
    if (before != 0) {
        uint32_t taken = pc != before + 4, *h = &history;
        uint8_t *g = &guess[((before >> 2) ^ (*h << 6)) & 4095];
        if ((*g >= 2) != taken) {
            at += sCost[FORESIGHT];
            why = FORESIGHT;
        }
        *g = taken ? *g + (*g < 3) : *g - (*g > 0);
        *h = (*h << 1 | taken) & 63;
        before = 0;
    }
    {
        Line *l = find(sCode[pc >> 7 & 127], 2, pc >> 7, &hit);
        if (!hit) {
            int from;
            t = second(pc >> 7, at, f, &from) + sCost[SECOND];
            l->tag = pc >> 7;
            at = t, why = CODE;
        }
        l->used = ++sTick;
    }
    if (sFree[o->unit] > at) {
        at = sFree[o->unit], why = WORK;
    }
    for (i = 0; i < 6; i++) {
        if (o->reads[i] != NONE && sReady[o->reads[i]] > at) {
            at = sReady[o->reads[i]], why = sWhy[o->reads[i]];
        }
    }
    if (o->kind & (LOAD | STORE | AHEAD | ZERO)) {
        uint32_t base = o->base != NONE ? (uint32_t)r[o->base] : 0;
        a = base + (uint32_t)o->offset + (o->index != NONE ? (uint32_t)r[o->index] : 0);
        a &= o->size == 16 ? ~15u : ~0u;
    }
    if (o->kind & STORE && a >= sVideoFrom && a < sVideoTo) {
        if (sVideoFree > at + 16 * sCost[VIDEO]) { /* 16 on their way */
            at = sVideoFree - 16 * sCost[VIDEO], why = VIDEO;
        }
        sVideoFree = (sVideoFree > at ? sVideoFree : at) + sCost[VIDEO];
        sBy[f].video++;
        sBy[f].videoBytes += o->size;
    } else if (o->kind & (STORE | ZERO) && a >> 7 != sQueueLine) {
        int from;
        if (sQueue[sQueueAt] > at) {
            at = sQueue[sQueueAt], why = QUEUE;
        }
        if (o->kind & ZERO) { /* the line is made, not read */
            Line *l = find(sL2[a >> 7 & 511], 8, a >> 7, &hit);
            l->tag = a >> 7, l->there = at, l->used = ++sTick;
        }
        sQueue[sQueueAt] = second(a >> 7, at, f, &from) + 8;
        sQueueAt = (sQueueAt + 1) & 15;
        sQueueLine = a >> 7;
    }
    if (at == sClock && sPair == 2) {
        at++;
    }
    sPair = at == sClock ? sPair + 1 : 1;
    sBy[f].cycles[why] += at - was;
    sBy[f].count++;
    sClock = at;
    sFree[o->unit] = at + o->busy;
    t = at + o->late;
    why = WORK;
    if (o->kind & (LOAD | AHEAD)) {
        Line *l = find(sL1[a >> 7 & 63], 4, a >> 7, &hit);
        if (!hit) {
            int from;
            uint64_t there = second(a >> 7, at, f, &from) + (sCost[SECOND]);
            l->tag = a >> 7;
            l->there = there;
        }
        l->used = ++sTick;
        if (l->there > t) {
            why = l->there > at + sCost[SECOND] ? MEMORY : SECOND;
            t = l->there;
        }
        for (i = a >> 3; o->kind & LOAD && i <= (a + o->size - 1) >> 3; i++) {
            if (sStored[i & 1023].at == i && sStored[i & 1023].when + sCost[HELD] > t) {
                t = sStored[i & 1023].when + sCost[HELD], why = HELD;
            }
        }
    }
    if (o->kind & STORE) {
        for (i = a >> 3; i <= (a + o->size - 1) >> 3; i++) {
            sStored[i & 1023].at = i, sStored[i & 1023].when = at;
        }
    }
    for (i = 0; i < 3; i++) {
        if (o->writes[i] != NONE) {
            int address = i > 0 && o->kind & (LOAD | STORE); /* (with update: that one does not wait) */
            sReady[o->writes[i]] = address ? at + 2 : t, sWhy[o->writes[i]] = address ? WORK : (uint8_t)why;
        }
    }
    if (o->kind & JUMP_IF) {
        before = pc;
    } else if (o->kind & JUMP_TO) {
        sClock += sCost[FORESIGHT], sBy[f].cycles[FORESIGHT] += sCost[FORESIGHT];
    }
}

static __attribute__((constructor)) void begin(void) {
    FILE *f = getenv("PPE_TABLE") != NULL ? fopen(getenv("PPE_TABLE"), "rb") : NULL;
    uint32_t head[5];

    if (f == NULL || fread(head, 4, 5, f) != 5) {
        return;
    }
    sFirst = head[0], sOpCount = head[1], sNameCount = head[2], sOn = head[3], sOff = head[4];
    sOps = malloc(sOpCount * sizeof(Op));
    sNames = malloc(sNameCount * 64);
    sBy = calloc(sNameCount, sizeof(*sBy));
    if (fread(sOps, sizeof(Op), sOpCount, f) != sOpCount || fread(sNames, 64, sNameCount, f) != sNameCount) {
        abort();
    }
    fclose(f);
    if (getenv("PPE_COST") != NULL) {
        sscanf(getenv("PPE_COST"), "%lu %lu %lu %lu %lu", &sCost[MEMORY], &sCost[SECOND], &sCost[VIDEO], &sCost[HELD], &sCost[FORESIGHT]);
    }
}

/* qemu's one way of printing the registers: "NIP ...", then "GPR%02d" and " %016lx" for each of them. */
int __vfprintf_chk(FILE *to, int flag, const char *format, va_list ap) {
    static uint64_t r[32];
    static uint32_t pc;
    static int next = -1;
    static int (*real)(FILE *, int, const char *, va_list);

    if (sOps != NULL) {
        if (format[0] == ' ' && format[1] == '%' && next >= 0) {
            r[next] = va_arg(ap, uint64_t);
            if (++next == 32) {
                next = -1;
                step(pc, r);
            }
            return 0;
        }
        if (format[0] == 'N' && format[1] == 'I' && format[2] == 'P') {
            pc = (uint32_t)va_arg(ap, uint64_t);
            next = 0;
            return 0;
        }
        if (format[0] == 'G' && format[1] == 'P' && format[2] == 'R') {
            return 0;
        }
        if (to != stderr && to != stdout) {
            return 0; /* the rest of them: CR, MSR, FPSCR */
        }
    }
    if (real == NULL) {
        real = (int (*)(FILE *, int, const char *, va_list))dlsym(RTLD_NEXT, "__vfprintf_chk");
    }
    return real(to, flag, format, ap);
}
