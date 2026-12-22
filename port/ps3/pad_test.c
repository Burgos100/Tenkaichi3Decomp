/*
 * ps3pad.c with a made-up libpad in place of the console's: what each controller says reaches its own player and no
 * other, a controller pulled out, the console's menu, and the motors. Big-endian, as the console, for the fields of
 * padData: with a powerpc64 compiler and qemu, and PSL1GHT's headers ($PS3DEV/ppu/include),
 *   powerpc64-linux-gnu-gcc -static -Iport/include -idirafter $PS3DEV/ppu/include port/ps3/pad_test.c && qemu-ppc64 a.out
 */
#include "ps3pad.c"
#include <assert.h>

unsigned gPortVBlanks;
static padInfo2 sInfo;
static padData sPad[PD_PORTS];
static padActParam sAct[PD_PORTS];
static int sActs;

int Port_Setting(const char *name, int def) { (void)name; return def; }
s32 ioPadInit(u32 max) { assert(max == PD_PORTS); return 0; }
s32 ioPadGetInfo2(padInfo2 *info) { *info = sInfo; return 0; }
s32 ioPadClearBuf(u32 port) { (void)port; return 0; }
s32 ioPadSetPortSetting(u32 port, u32 setting) { (void)port; assert(setting == 2); return 0; }
s32 ioPadGetData(u32 port, padData *data) { *data = sPad[port]; sPad[port].len = 0; return 0; } /* (told once) */
u32 ioPadSetActDirect(u32 port, padActParam *act) { sAct[port] = *act; sActs++; return 0; }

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
    puts("ps3pad: ok");
    return 0;
}
