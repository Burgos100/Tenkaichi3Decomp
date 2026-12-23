/*
 * The pads on PS3: LV2's libpad (io/pad) → the game's PS2 18-byte pad frame.
 *
 * The frame (the game's own pads: scePad2Read via plat_stub.c, which gets here through Port_PadRead):
 *     data[0] = the left/right/down/up/start/R3/L3/select keys' bits, pressed = 0 (active low)
 *     data[1] = square/cross/circle/triangle/R1/L1/R2/L2, pressed = 0
 *     data[2..5] = right stick x, y, left stick x, y (0x80 at rest)
 *     data[6..17] = the pressure of right, left, up, down, triangle, circle, cross, square, L1, R1, L2, R2
 *
 * libpad's padData is the same table in big-endian u16 fields with the value in the low byte
 * (verified by disassembling PSL1GHT's generated code for the struct, port/ps3/padprobe.sh):
 *     byte 9  = the first group's bits, pressed = 1 (active high): left 0x80 down 0x40 right 0x20
 *               up 0x10 start 0x08 R3 0x04 L3 0x02 select 0x01
 *     byte 11 = the second group: square 0x80 cross 0x40 circle 0x20 triangle 0x10 R1 0x08
 *               L1 0x04 R2 0x02 L2 0x01
 *     bytes 13, 15, 17, 19 = right x, right y, left x, left y
 *     bytes 21..43 = pressures, in the same order as the frame
 * So the conversion is: the two digital bytes inverted (the game's more is the PS2's less), the
 * stick bytes taken as they are, the pressure bytes taken as they are.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <io/pad.h>
#include "ps3_config.h"
#include "ps3panel.h"

extern int Port_Setting(const char *name, int def); /* plat_settings.c */

#define PD_PORTS 2

static int sPadOn;      /* 0 not yet started, -1 libpad refused, 1 running */
static unsigned sKnown; /* which ports were connected last read (bit per port) */
static int sSmallMotor[MAX_PADS], sLargeMotor[MAX_PADS];
/* libpad zero-fills padData when the pad has no new input (len == 0). Keep the last real frame per port:
   a zero-filled frame would put the sticks at 0 (full up-left) and make the game's menus move by themselves. */
static unsigned char sLast[PD_PORTS][18];

static void pad_idle(unsigned char *data) {
    memset(data, 0, 18);
    data[0] = 0xFF; data[1] = 0xFF;
    data[2] = data[3] = data[4] = data[5] = 0x80;
}

/* test_pads=1: a run with nobody at the controllers. Both are there and say what USRDIR/test_pads.txt has, a step a
   line: "first last port buttons sticks", from one blank of the game (gPortVBlanks) to another, the buttons as the
   PAD_ bits of include/sys/pad.h and the sticks as the frame's four bytes (80808080 at rest), both in hex. What the
   game asks of the motors goes to the log. */
#define STEPS_MAX 64
static struct { unsigned first, last, port, buttons, sticks; } sStep[STEPS_MAX];
static int sSteps = -1; /* -1 not read yet */
static int sScripted;

static int pads_scripted(void) {
    if (sSteps < 0) {
        FILE *f = Port_Setting("test_pads", 0) ? fopen(Port_GamePath("test_pads.txt"), "r") : NULL;
        sSteps = 0;
        if (f != NULL) {
            sScripted = 1;
            while (sSteps < STEPS_MAX && fscanf(f, "%u %u %u %x %x", &sStep[sSteps].first, &sStep[sSteps].last,
                                                &sStep[sSteps].port, &sStep[sSteps].buttons, &sStep[sSteps].sticks) == 5) {
                sSteps++;
            }
            fclose(f);
        }
    }
    return sScripted;
}

static void pad_script(unsigned port, unsigned char *data) {
    extern unsigned gPortVBlanks; /* plat_stub.c */
    int i, k;

    pad_idle(data);
    for (i = 0; i < sSteps; i++) {
        if (sStep[i].port == port && gPortVBlanks >= sStep[i].first && gPortVBlanks <= sStep[i].last) {
            data[0] &= (unsigned char)~sStep[i].buttons;
            data[1] &= (unsigned char)~(sStep[i].buttons >> 8);
            for (k = 0; k < 4; k++) {
                data[2 + k] = (unsigned char)(sStep[i].sticks >> (24 - 8 * k));
            }
        }
    }
}

void Port_PadVibrate(int socket, int small, int large);
static void motors_off(void) {
    int i;
    for (i = 0; i < PD_PORTS; i++) {
        Port_PadVibrate(i, 0, 0);
    }
}

static int pads_on(void) {
    if (sPadOn != 0) {
        return sPadOn > 0;
    }
    if (ioPadInit(PD_PORTS) != 0) {
        sPadOn = -1;
        return 0;
    }
    sPadOn = 1;
    atexit(motors_off);
    return 1;
}

/* Whether the port has a controller (scePad2GetState): without one the game says so, stops the fight it was in and
   does not offer "1P vs 2P". A run that presses the buttons itself (test_autopilot) needs none in the first port, and
   the fights that compare builds (test_bench) none at all. */
int Port_PadConnected(int socket) {
    padInfo2 info;

    if (pads_scripted() || (socket == 0 && Port_Setting("test_autopilot", 0)) || Port_Setting("test_bench", 0)) {
        return 1;
    }
    if (!pads_on() || socket < 0 || socket >= PD_PORTS) {
        return 0;
    }
    if (ioPadGetInfo2(&info) != 0 || (info.port_status[socket] & 1) == 0) {
        sKnown &= ~(1u << socket); /* (it is set up again when it comes back) */
        return 0;
    }
    return 1;
}

/* One pad's reading, as the 18-byte frame. Returns 0 when the pad is not attached. */
static int pad_read(int socket, unsigned char *data) {
    padInfo2 info;
    padData d;

    if (socket < 0 || socket >= PD_PORTS) {
        return 0;
    }
    if (pads_scripted()) {
        pad_script((unsigned)socket, data);
        return 18;
    }
    if (!pads_on()) {
        return 0;
    }
    if (ioPadGetInfo2(&info) != 0 || (info.port_status[socket] & 1) == 0) {
        sKnown &= ~(1u << socket);
        return 0; /* plat_stub.c marks the pad idle */
    }
    if (!(sKnown & (1u << socket))) {
        sKnown |= 1u << socket;
        ioPadClearBuf(socket);                 /* drop what was in the buffer before the pad connected */
        ioPadSetPortSetting(socket, PAD_SETTINGS_PRESS_ON); /* the frame has the pressure */
        sSmallMotor[socket] = sLargeMotor[socket] = 0; /* a new motor starts still */
        pad_idle(sLast[socket]);               /* until the pad reports its first real frame */
    }
    if (info.info & 1) {
        /* The console's own menu is up and takes the controllers: nothing of them is for the game, and what was held
           when it opened is not held any more. */
        pad_idle(sLast[socket]);
        memcpy(data, sLast[socket], 18);
        return 18;
    }
    memset(&d, 0, sizeof(d));
    if (ioPadGetData(socket, &d) != 0) {
        sKnown &= ~(1u << socket); /* gone or failing: idle again */
        return 0;
    }
    if (d.len == 0) {
        /* No new input: the frame is still the last one the pad reported. */
        memcpy(data, sLast[socket], 18);
        return 18;
    }
    {
        const unsigned char *in = (const unsigned char *)&d;
        int i;
        data[0] = (unsigned char)~in[9];
        data[1] = (unsigned char)~in[11];
        for (i = 0; i < 4; i++) {
            data[2 + i] = in[13 + i * 2];
        }
        for (i = 0; i < 12; i++) {
            data[6 + i] = in[21 + i * 2];
        }
    }
    memcpy(sLast[socket], data, 18);
    return 18;
}

int Port_PadRead(int socket, unsigned char *data) {
    int there = pad_read(socket, data);

    if (there) {
        Panel_Pad(socket, data);
    }
    return there;
}

/* The game's motor command (plat_stub.c's sceVibSetActParam): small = the small motor's on/off,
   large = the large motor's power, 0..127. The controls are sent as they change, not every frame. */
void Port_PadVibrate(int socket, int small, int large) {
    padActParam act;

    if (socket < 0 || socket >= PD_PORTS || !(sScripted || (sKnown & (1u << socket)))) {
        return;
    }
    if ((small != 0) == (sSmallMotor[socket] != 0) && large == sLargeMotor[socket]) {
        return;
    }
    sSmallMotor[socket] = small;
    sLargeMotor[socket] = large;
    memset(&act, 0, sizeof(act));
    act.small_motor = (u8)(small != 0);
    act.large_motor = (u8)(large * 255 / 127);
    if (sScripted) {
        fprintf(stderr, "bt3: pad %d motors: small %d, large %d of 255\n", socket, act.small_motor, act.large_motor);
        return;
    }
    ioPadSetActDirect((u32)socket, &act);
}
