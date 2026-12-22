/*
 * The fight's values as text, one line each time they change, for comparing the PC and the PS3 by name
 * (port/ps3/referencia/compare_state.py): PC with BT3_STATE=1, PS3 with test_demo=1 in bt3_settings.txt.
 * Everything is printed as numbers (floats as their bits), so byte order does not matter. Read only.
 * Called at every vertical blank (Port_Trace: headless.c on PC, ps3compat.c on PS3).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "port_addr.h"
#if defined(PORT_PS3)
#include "ps3_config.h"
#endif

/* The game's variables are read as 32-bit words and its pointers passed as such: a port file's own pointers are
   64-bit on the PS3. */
extern uint32_t gBtlSeq;
extern int BtlSeq_GetState(void);
extern uint32_t BtlSeq_GetClock(void);
extern int BtlCharApi_GetHp(int objId);
extern int BtlCharApi_GetKi(int objId);
extern int BtlCharApi_GetAction(int objId);
extern int BtlCharApi_GetStunTimer(int objId);
extern void BtlCharApi_GetPos(int objId, void *vec4);
extern void BtlCharApi_GetRot(int objId, void *vec4);
extern unsigned long long gPortRandNext; /* plat_sys.c: libc rand */
extern int gRandIndex;                   /* src/sys/rand.c: the twister */
extern uint32_t gRandState[624];

static int trace_on(void) {
    static int on = -1;
    if (on < 0) {
#if defined(PORT_PS3)
        extern int Port_Setting(const char *name, int def);
        on = Port_Setting("test_demo", 0) != 0;
#else
        on = getenv("BT3_STATE") != NULL;
#endif
    }
    return on;
}

/* The game heap (same PS2 addresses in every build) as it is when the Nth line is printed, to look for what differs
   underneath the printed values: PC with BT3_STATE_DUMP=N, PS3 with test_state_dump=N. */
static void dump_heap(int line) {
    static int want = -1;
    FILE *fp;

    if (want < 0) {
#if defined(PORT_PS3)
        extern int Port_Setting(const char *name, int def);
        want = Port_Setting("test_state_dump", 0);
#else
        want = getenv("BT3_STATE_DUMP") != NULL ? atoi(getenv("BT3_STATE_DUMP")) : 0;
#endif
    }
    if (line != want) {
        return;
    }
#if defined(PORT_PS3)
    fp = fopen(Port_WritePath("heap_state.bin"), "wb");
#else
    fp = fopen("port/build/heap_state.bin", "wb");
#endif
    if (fp != NULL) {
        fwrite(Port_Ptr(0x3BE730), 1, 0x1EFB014 - 0x3BE730, fp);
        fclose(fp);
    }
    fprintf(stderr, "trace: heap at line %d %s\n", line, fp != NULL ? "written" : "not written");
}

void Port_StateTraceBlank(void) {
    static char last[640];
    static uint32_t vec[4] __attribute__((aligned(16)));
    char line[640];
    const uint32_t *clock;
    uint32_t h = 2166136261u;
    int i, k, n;

    {
        extern void Port_TestFightBlank(void); /* port/src/test_fight.c */
        Port_TestFightBlank();
    }
    if (!trace_on()) {
        return;
    }
    {   /* a sign of life for a run that stops advancing */
        static unsigned blanks;
        if (++blanks % 300 == 0) {
            fprintf(stderr, "trace: blank %u seq %d\n", blanks, gBtlSeq != 0 ? BtlSeq_GetState() : -1);
        }
    }
    if (gBtlSeq == 0 || BtlSeq_GetState() < 2) {
        return;
    }
    clock = (const uint32_t *)(uintptr_t)BtlSeq_GetClock();
    for (i = 0; i < 624; i++) {
        h = (h ^ gRandState[i]) * 16777619u;
    }
    n = snprintf(line, sizeof(line), "seq=%d tick=%u rand=%016llx mt=%d,%08x", BtlSeq_GetState(), (unsigned)clock[0],
                 gPortRandNext, gRandIndex, (unsigned)h);
    for (k = 0; k < 2; k++) {
        n += snprintf(line + n, sizeof(line) - n, " p%d.hp=%d p%d.ki=%d p%d.action=%d p%d.stun=%d", k,
                      BtlCharApi_GetHp(k), k, BtlCharApi_GetKi(k), k, BtlCharApi_GetAction(k), k,
                      BtlCharApi_GetStunTimer(k));
        BtlCharApi_GetPos(k, vec);
        n += snprintf(line + n, sizeof(line) - n, " p%d.pos=%08x,%08x,%08x", k, (unsigned)vec[0], (unsigned)vec[1],
                      (unsigned)vec[2]);
        BtlCharApi_GetRot(k, vec);
        n += snprintf(line + n, sizeof(line) - n, " p%d.rot=%08x,%08x,%08x", k, (unsigned)vec[0], (unsigned)vec[1],
                      (unsigned)vec[2]);
    }
    if (strcmp(line, last) != 0) {
        strcpy(last, line);
        static int lines;
        fprintf(stderr, "state %s\n", line);
        dump_heap(++lines);
    }
}
