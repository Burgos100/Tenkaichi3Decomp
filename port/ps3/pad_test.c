/*
 * ps3pad.c with a made-up libpad in place of the console's: what each controller says reaches its own player and no
 * other, a controller pulled out, the console's menu, and the motors. Big-endian, as the console, for the fields of
 * padData: with a powerpc64 compiler and qemu, and PSL1GHT's headers ($PS3DEV/ppu/include),
 *   powerpc64-linux-gnu-gcc -static -Iport/include -Iport/ps3 -idirafter $PS3DEV/ppu/include port/ps3/pad_test.c && qemu-ppc64 a.out
 */
#include "ps3pad.c"
#include "ps3panel.c"
#include "ps3auto.h"
#include <assert.h>

unsigned gPortVBlanks;
static padInfo2 sInfo;
static padData sPad[PD_PORTS];
static padActParam sAct[PD_PORTS];
static int sActs;

int gRsx3dHeight = 448, gRsxOptions;
uint32_t gRsx3dSize[2] = {512, 448};
static int sSaved, sWritten;
const char *Port_GamePath(const char *name) { return name; }
s64 sysGetSystemTime(void) { return 0; }
int Port_Setting(const char *name, int def) { (void)name; return def; }
void Port_SettingSave(const char *name, int value) { (void)name; sSaved = value; }
void Port_SettingsWrite(void) { sWritten++; }
void Port_DiagPanel(const char *setting, int on) { (void)setting; (void)on; }
void Port_Ps3VideoTimes(uint64_t *waitNs, uint64_t *rsxNs, uint32_t *pictures) { *waitNs = *rsxNs = *pictures = 0; }
s32 ioPadInit(u32 max) { assert(max == PD_PORTS); return 0; }
s32 ioPadGetInfo2(padInfo2 *info) { *info = sInfo; return 0; }
s32 ioPadClearBuf(u32 port) { (void)port; return 0; }
s32 ioPadSetPortSetting(u32 port, u32 setting) { (void)port; assert(setting == 2); return 0; }
s32 ioPadGetData(u32 port, padData *data) { *data = sPad[port]; sPad[port].len = 0; return 0; } /* (told once) */
u32 ioPadSetActDirect(u32 port, padActParam *act) { sAct[port] = *act; sActs++; return 0; }

/* The bits a pad says are down in a frame that is idle but for them, and what the game is told of it. */
static unsigned told(int socket, unsigned bits) {
    unsigned char d[18] = {(unsigned char)~(bits >> 8), (unsigned char)~bits, 1, 2, 3, 4};
    Panel_Pad(socket, d);
    assert(d[2] == 1 || (d[2] == 0x80 && d[0] == 0xFF && d[1] == 0xFF));
    return ((unsigned)(d[0] << 8 | d[1]) ^ 0xFFFF) | (d[2] == 1 ? 0 : 0x10000); /* bit 16: the game does not have the pad */
}

static void panel(void) {
    int i;

    assert(told(0, 0x40) == 0x40 && told(0, 0) == 0 && gPanelFps60 == 0);
    assert(told(0, 0x0400) == 0x0400 && told(0, 0x0600) == 0x10000);       /* opens */
    assert(told(1, 0x80) == 0x10000 && told(1, 0) == 0x10000);              /* nobody plays */
    assert(told(0, 0) == 0x10000 && told(0, 0x40) == 0x10000 && gPanelFps60 == 1 && sSaved == 1);
    assert(told(0, 0x40) == 0x10000 && gPanelFps60 == 1);                   /* held: once */
    told(0, 0x4000); told(0, 0); told(0, 0x2000);
    assert(gRsx3dHeight == 576 && sSaved == 576);
    told(0, 0); told(0, 0x4000); told(0, 0); told(0, 0x40);
    assert(gRsxOptions == RSX_SMOOTH && sSaved == 1);
    told(0, 0); told(0, 8);                                                 /* R1: the other tab, from its first row */
    assert(sTab == 1 && sRow == 0);
    for (i = 0; i < 4 + ROWS_FX; i++) { /* up, past the first to the last */
        told(0, 0); told(0, 0x1000);
    }
    told(0, 0); told(0, 0x40);
    assert(sRow == 3 && Port_FxOff(8) && !Port_FxOff(16) && sSaved == 8);
    told(0, 0); told(0, 4); told(0, 0); told(0, 0x4000); told(0, 0); told(0, 0x8000); /* L1, and back to 448 */
    assert(sTab == 0 && gRsx3dHeight == 448 && sWritten == 0);
    told(0, 0);
    assert(told(0, 0x20) == 0x10000 && sWritten == 1);                      /* closes; the circle is not for the game */
    assert(told(0, 0x20) == 0x10000 && told(0, 0) == 0 && told(0, 0x20) == 0x20 && told(1, 0x80) == 0x10000 && told(1, 0) == 0);
}

/* So many seconds of a scene that takes the RSX `fixed` us and `pixels` more at the smallest size: the steps over two
   blanks, and the changes of size. jerk: one step in so many is a slow one, at any size. */
static void scene(AutoSize *a, uint64_t *now, int seconds, uint32_t fixed, uint32_t pixels, int jerk, int *late, int *moves) {
    static const uint32_t kPixels[3] = {100, 257, 402}; /* 512 x 448, 1024 x 576, 1280 x 720 */
    uint32_t before = 0;
    int i;

    for (i = *late = *moves = 0; i < seconds * 30; i++, *now += 33367) { /* a step's time is known in the next */
        uint32_t us = fixed + pixels * kPixels[a->size] / 100u * (uint32_t)(95 + i * 7 % 11) / 100u;
        int was = a->size;
        *late += us > 33000;
        us = jerk && i % jerk == 0 ? 60000 : us;
        *moves += Auto_Step(a, *now, before != 0 ? before : us) != was;
        before = us;
    }
}

static void sizes(void) {
    static AutoSize a;
    uint64_t now = 1000000;
    int late, moves;

    scene(&a, &now, 10, 3000, 3000, 0, &late, &moves);   /* light: the largest, in a few seconds */
    printf("size %d, late %d, moves %d\n", a.size, late, moves);
    assert(a.size == 2 && late == 0 && moves == 2);
    scene(&a, &now, 120, 8000, 8000, 0, &late, &moves);  /* 28 ms at 576, 39 at 720 */
    printf("size %d, late %d, moves %d\n", a.size, late, moves);
    assert(a.size == 1 && late <= 24 && moves <= 12);
    scene(&a, &now, 120, 10000, 14000, 0, &late, &moves); /* fits only at 448 */
    printf("size %d, late %d, moves %d\n", a.size, late, moves);
    assert(a.size == 0 && late <= 12 && moves <= 6);
    scene(&a, &now, 20, 40000, 1000, 0, &late, &moves);  /* at none: it does not go on trying */
    assert(a.size == 0 && moves == 0);
    scene(&a, &now, 60, 3000, 3000, 20, &late, &moves);  /* light again, with a jerk now and then */
    printf("size %d, late %d, moves %d\n", a.size, late, moves);
    assert(a.size == 2);
}

int main(void) {
    static const unsigned char idle[6] = {0xFF, 0xFF, 0x80, 0x80, 0x80, 0x80};
    unsigned char a[18], b[18];

    assert(!Port_PadConnected(0) && !Port_PadConnected(1) && !Port_PadRead(0, a));
    sInfo.port_status[0] = sInfo.port_status[1] = 1;
    assert(Port_PadConnected(0) && Port_PadConnected(1) && !Port_PadConnected(2));
    assert(Port_PadRead(0, a) == 18 && memcmp(a, idle, 6) == 0); /* nothing said yet */

    sPad[0].len = sPad[1].len = 24;
    sPad[0].BTN_CROSS = 1; sPad[0].BTN_UP = 1; sPad[0].ANA_L_H = 0x12; sPad[0].ANA_L_V = 0x34; sPad[0].ANA_R_H = 0x56; sPad[0].ANA_R_V = 0x78;
    sPad[1].BTN_SQUARE = 1; sPad[1].BTN_START = 1; sPad[1].ANA_L_H = 0xFF; sPad[1].PRE_SQUARE = 0x9A;
    assert(Port_PadRead(0, a) == 18 && Port_PadRead(1, b) == 18);
    /* the bits of include/sys/pad.h, 0 = down; right x, y, left x, y; the pressures from right on, square the 8th */
    assert(a[0] == (0xFF & ~0x10) && a[1] == (0xFF & ~0x40) && a[2] == 0x56 && a[3] == 0x78 && a[4] == 0x12 && a[5] == 0x34);
    assert(b[0] == (0xFF & ~0x08) && b[1] == (0xFF & ~0x80) && b[4] == 0xFF && b[6 + 7] == 0x9A);
    assert(Port_PadRead(0, a) == 18 && a[1] == (0xFF & ~0x40)); /* nothing new: still held */

    sInfo.info = 1; /* the console's menu: nothing is held, not after it either */
    assert(Port_PadRead(0, a) == 18 && memcmp(a, idle, 6) == 0);
    sInfo.info = 0;
    assert(Port_PadRead(0, a) == 18 && memcmp(a, idle, 6) == 0);

    Port_PadVibrate(1, 0, 127); Port_PadVibrate(1, 0, 127);
    assert(sActs == 1 && sAct[1].large_motor == 255 && sAct[1].small_motor == 0 && sAct[0].large_motor == 0);
    sInfo.port_status[1] = 0; /* pulled out while it shook, and back: it is told again */
    assert(!Port_PadConnected(1) && Port_PadConnected(0));
    Port_PadVibrate(1, 1, 127);
    assert(sActs == 1);
    sInfo.port_status[1] = 1;
    assert(Port_PadConnected(1) && Port_PadRead(1, b) == 18 && memcmp(b, idle, 6) == 0);
    Port_PadVibrate(1, 1, 127);
    assert(sActs == 2 && sAct[1].large_motor == 255 && sAct[1].small_motor == 1);
    motors_off();
    assert(sActs == 3 && sAct[1].large_motor == 0 && sAct[1].small_motor == 0);
    panel();
    sizes();
    puts("ps3pad: ok");
    return 0;
}
