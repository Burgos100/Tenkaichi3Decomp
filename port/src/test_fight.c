/*
 * Test fights in place of the attract demo's (PC with BT3_DEMO, PS3 with test_demo=1), CPU against CPU with no time
 * limit:
 *   BT3_TEST_KO=<% of health>, PS3 test_ko      one fight, which ends by KO
 *   BT3_ROSTER=<count>, PS3 test_roster         <count> fights in a row, from fight number BT3_ROSTER_START /
 *                                               test_roster_start, going through the characters and the stages, each
 *                                               left after BT3_ROSTER_TICKS / test_roster_ticks of the battle clock
 *   BT3_BENCH=<ticks>, PS3 test_bench           two fights, to compare builds: one of the demo's pairs on the whole
 *                                               screen, then on a split one, each left after <ticks> of the battle
 *                                               clock (30 a second). Each is the same in every run; the split
 *                                               screen's stage is another model, so the second is not the first
 * 81 roster fights load all 161 characters (a transformation is a character of its own) and all 35 stages.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "port_addr.h"

/* (the game's pointers are passed as such and only 0 is: a port file's own pointers are 64-bit on the PS3) */
extern void Battle_ClearWork(void);
extern void BattleSetup_SetRule(int screenMode, int mode, int bgm, int timeLimit, int announcer, int stage, int unk10);
extern void BattleSetup_SetSide(int side, int control, int pad, int members, int unk1FC, int unk200, int lead, void *bits);
extern void BattleSetup_SetMember(int side, int idx, int chara, int costume, int variant, int cpuLevel, float health,
                                  void *items);
extern void BattleSetup_Finish(void);
extern int CpuLevel_FromSetting(int setting);
extern void BattleResult_Set(int flags, int reason);
extern uint32_t gBtlSeq;
extern int BtlSeq_GetState(void);
extern uint32_t BtlSeq_GetClock(void);
extern void Rand_Seed(uint32_t seed);   /* src/sys/rand.c: the twister */
extern void Rand_SeedFloat(float seed); /* mathf_pc.c: the VU0's and libc's */

static unsigned sLeaveAt; /* the battle clock at which a roster fight is left; 0: it ends by itself */
static unsigned sEndBlanks; /* blanks spent in the sequence's last state */
static int sOn;             /* a test fight was set up */
static int sState;          /* the sequence's, a blank ago */

static int option(const char *setting, const char *env) {
#if defined(PORT_PS3)
    extern int Port_Setting(const char *name, int def);
    (void)env;
    return Port_Setting(setting, 0);
#else
    const char *e = getenv(env);
    (void)setting;
    return e != NULL ? atoi(e) : 0;
#endif
}

/* What the game holds of its heap: the sum of the used blocks (include/sys/heap.h: magic, used, ..., size). */
static void print_heap(void) {
    const uint8_t *p = Port_Ptr(0x3BE730), *end = Port_Ptr(0x1EFB014);
    uint32_t used = 0, blocks = 0;

    while (p + 32 <= end && *(const uint32_t *)p != 0x53484254) {
        p += 16;
    }
    while (p + 32 <= end && *(const uint32_t *)p == 0x53484254) {
        const uint32_t *b = (const uint32_t *)p;
        if (b[1] != 0) {
            used += b[4];
            blocks++;
        }
        if ((int32_t)b[4] <= 0) {
            break;
        }
        p += b[4];
    }
    fprintf(stderr, "test fight: heap used %u bytes in %u blocks\n", used, blocks);
}

/* Sets up test fight number `done` (the fights already run) if one was asked for; 0: none. */
int Port_TestFight(int done) {
    int count = option("test_roster", "BT3_ROSTER");
    int bench = option("test_bench", "BT3_BENCH");
    int chara[2] = {0, 0x1E};
    int stage = 0x19;
    int hp = 100;
    int i;

    sLeaveAt = 0;
    sEndBlanks = 0;
    sOn = 0;
    if (count > 0) {
        int fight = option("test_roster_start", "BT3_ROSTER_START") + done;
        int ticks = option("test_roster_ticks", "BT3_ROSTER_TICKS");

        print_heap();
        if (done >= count) {
            return 0;
        }
        chara[0] = 2 * fight % 161;
        chara[1] = (2 * fight + 1) % 161;
        stage = fight % 35;
        sLeaveAt = ticks > 0 ? ticks : 90;
        fprintf(stderr, "test fight: number %d, characters %d and %d, stage %d\n", fight, chara[0], chara[1], stage);
    } else if (bench > 0) {
        if (done > 1) {
            return 0;
        }
        sLeaveAt = bench;
        chara[0] = 5, chara[1] = 0x25, stage = 1; /* the demo's pair number 8 */
        if (option("test_stage", "BT3_STAGE") > 0) { /* another stage, and the controllers' (test_pads) if test_human */
            stage = option("test_stage", "BT3_STAGE");
        }
        fprintf(stderr, "test fight: %s screen\n", done == 0 ? "whole" : "split");
    } else {
        hp = option("test_ko", "BT3_TEST_KO");
        if (hp <= 0 || done > 0) {
            return 0;
        }
        fprintf(stderr, "test fight: to a KO from %d%% of health\n", hp);
    }
    sOn = 1;
    Battle_ClearWork();
    BattleSetup_SetRule(bench > 0 && done == 1, 0, 8, 0, 4, stage, 0); /* single battle, no time limit */
    i = option("test_human", "BT3_HUMAN") > 0 ? 0 : 2;
    BattleSetup_SetSide(0, i, 0, 1, 1, 1, 0, NULL);
    BattleSetup_SetSide(1, i, 1, 1, 1, 1, 0, NULL);
    for (i = 0; i < 2; i++) {
        BattleSetup_SetMember(i, 0, chara[i], 0, 0, CpuLevel_FromSetting(2), (float)hp, NULL);
    }
    BattleSetup_Finish();
    return 1;
}

/* Every vertical blank: a roster fight is left, as from the pause menu, once it has run its time; after a finished
   fight the single battle's result menu, which nobody is there to answer, is left the same way. */
void Port_TestFightBlank(void) {
    int state;

    if (!sOn || gBtlSeq == 0) {
        return;
    }
    state = BtlSeq_GetState();
    if (state != sState && option("test_bench", "BT3_BENCH") > 0) { /* the same in every run, however long it loaded */
        Rand_Seed(1);
        Rand_SeedFloat(0.5f);
    }
    sState = state;
    if (sLeaveAt != 0 && state == 3 && *(const uint32_t *)(uintptr_t)BtlSeq_GetClock() >= sLeaveAt) {
        sLeaveAt = 0;
        BattleResult_Set(8 /* BTL_RESULT_ABORT */, 0);
    } else if (state == 6 && ++sEndBlanks == 90) {
        BattleResult_Set(8, 0);
    }
}
